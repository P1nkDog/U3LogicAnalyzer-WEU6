#include "u3la.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    EDGE_RISING  = 0,
    EDGE_FALLING = 1,
    EDGE_ANY     = 2
} edge_kind_t;

typedef struct {
    uint64_t count;
    double min_ns;
    double max_ns;
    double sum_ns;
} stat_agg_t;

typedef struct {
    bool initialized;
    uint8_t last_level;
    uint64_t last_edge_sample;
    uint64_t edges;
    uint64_t rising_edges;
    uint64_t falling_edges;
    uint64_t high_samples;
    bool has_rising;
    uint64_t last_rising_sample;
    stat_agg_t high_pulse;
    stat_agg_t low_pulse;
    stat_agg_t period;
} meas_ch_t;

typedef struct {
    const u3la_sr_meta_t *meta;
    uint16_t watch_mask;
    bool started;
    uint16_t prev_word;
    meas_ch_t ch[U3LA_WEU6_LOGIC_CHANNELS];

    /* Optional inter-channel delay tracking */
    bool has_delay;
    int delay_ch_a;
    edge_kind_t delay_edge_a;
    int delay_ch_b;
    edge_kind_t delay_edge_b;
    bool pending_a;
    uint64_t pending_a_sample;
    double *delays_ns;
    size_t delay_count;
    size_t delay_cap;
} meas_ctx_t;

static void agg_add(stat_agg_t *a, double val)
{
    if (a->count == 0) {
        a->min_ns = val;
        a->max_ns = val;
    } else {
        if (val < a->min_ns) a->min_ns = val;
        if (val > a->max_ns) a->max_ns = val;
    }
    a->sum_ns += val;
    a->count++;
}

static void emit_stat_agg(u3la_json_t *j, const char *key, const stat_agg_t *a)
{
    u3la_json_key(j, key);
    if (a->count == 0) {
        u3la_json_null(j);
        return;
    }
    u3la_json_begin_object(j);
    u3la_json_kv_double(j, "min", a->min_ns);
    u3la_json_kv_double(j, "avg", a->sum_ns / (double)a->count);
    u3la_json_kv_double(j, "max", a->max_ns);
    u3la_json_end_object(j);
}

static bool edge_matches(edge_kind_t kind, uint8_t new_lvl)
{
    if (kind == EDGE_ANY) return true;
    if (kind == EDGE_RISING) return new_lvl == 1U;
    return new_lvl == 0U;
}

static void push_delay(meas_ctx_t *m, double ns)
{
    if (m->delay_count == m->delay_cap) {
        size_t ncap = (m->delay_cap == 0) ? 64 : m->delay_cap * 2;
        double *nb = (double *)realloc(m->delays_ns, ncap * sizeof(double));
        if (!nb) return;
        m->delays_ns = nb;
        m->delay_cap = ncap;
    }
    m->delays_ns[m->delay_count++] = ns;
}

static int cmp_double_asc(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static int measure_chunk_cb(uint64_t chunk_start,
                            const uint8_t *data,
                            uint64_t num_samples,
                            uint8_t unitsize,
                            void *user_data)
{
    meas_ctx_t *m = (meas_ctx_t *)user_data;
    const int nch = (int)m->meta->total_probes;
    const double ns_per_sample = 1e9 / (double)m->meta->samplerate_hz;

    for (uint64_t s = 0; s < num_samples; s++) {
        uint16_t word = data[s * unitsize];
        if (unitsize >= 2) {
            word |= (uint16_t)((uint16_t)data[s * unitsize + 1] << 8);
        }

        uint64_t abs_idx = chunk_start + s;
        if (!m->started) {
            m->prev_word = word;
            for (int ch = 0; ch < nch; ch++) {
                uint8_t lvl = (uint8_t)((word >> ch) & 1U);
                m->ch[ch].initialized = true;
                m->ch[ch].last_level = lvl;
                m->ch[ch].last_edge_sample = abs_idx;
            }
            m->started = true;
            continue;
        }

        uint16_t diff = (uint16_t)((word ^ m->prev_word) & m->watch_mask);
        if (diff == 0)
            continue;

        uint16_t rem = diff;
        while (rem) {
            int ch = __builtin_ctz((unsigned int)rem);
            rem &= (uint16_t)(rem - 1U);

            meas_ch_t *st = &m->ch[ch];
            uint64_t run = abs_idx - st->last_edge_sample;
            uint8_t prev_lvl = st->last_level;
            uint8_t new_lvl = (uint8_t)(prev_lvl ^ 1U);

            if (prev_lvl == 1U) {
                st->high_samples += run;
            }

            if (st->edges >= 1) {
                double pulse_ns = (double)run * ns_per_sample;
                if (prev_lvl == 1U) {
                    agg_add(&st->high_pulse, pulse_ns);
                } else {
                    agg_add(&st->low_pulse, pulse_ns);
                }
            }

            st->edges++;
            if (new_lvl == 1U) {
                st->rising_edges++;
                if (st->has_rising) {
                    agg_add(&st->period, (double)(abs_idx - st->last_rising_sample) * ns_per_sample);
                }
                st->has_rising = true;
                st->last_rising_sample = abs_idx;
            } else {
                st->falling_edges++;
            }

            st->last_level = new_lvl;
            st->last_edge_sample = abs_idx;
        }

        /* Delay check: evaluate B first if A already pending, then A */
        if (m->has_delay) {
            if (m->pending_a && (diff & (uint16_t)(1U << m->delay_ch_b))) {
                uint8_t new_b = (uint8_t)((word >> m->delay_ch_b) & 1U);
                if (edge_matches(m->delay_edge_b, new_b)) {
                    push_delay(m, (double)(abs_idx - m->pending_a_sample) * ns_per_sample);
                    m->pending_a = false;
                }
            }
            if (diff & (uint16_t)(1U << m->delay_ch_a)) {
                uint8_t new_a = (uint8_t)((word >> m->delay_ch_a) & 1U);
                if (edge_matches(m->delay_edge_a, new_a)) {
                    m->pending_a = true;
                    m->pending_a_sample = abs_idx;
                }
            }
        }

        m->prev_word = word;
    }

    return 0;
}

static bool parse_edge_spec(const u3la_sr_meta_t *meta, const char *tok,
                            int *out_ch, edge_kind_t *out_edge)
{
    const char *colon = strchr(tok, ':');
    if (!colon || colon == tok || colon[1] == '\0')
        return false;

    char cname[32];
    size_t clen = (size_t)(colon - tok);
    if (clen >= sizeof(cname)) return false;
    memcpy(cname, tok, clen);
    cname[clen] = '\0';

    int idx = u3la_sr_find_probe(meta, cname);
    if (idx < 0) return false;

    const char *ek = colon + 1;
    if (g_ascii_strcasecmp(ek, "rising") == 0)       *out_edge = EDGE_RISING;
    else if (g_ascii_strcasecmp(ek, "falling") == 0) *out_edge = EDGE_FALLING;
    else if (g_ascii_strcasecmp(ek, "edge") == 0)    *out_edge = EDGE_ANY;
    else return false;

    *out_ch = idx;
    return true;
}

int u3la_cmd_measure(int argc, char **argv)
{
    const char *sr_path = NULL;
    const char *ch_spec = NULL;
    const char *delay_spec = NULL;
    bool has_start_ms = false, has_end_ms = false;
    double start_ms = 0.0, end_ms = 0.0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: u3la-engine measure <file.sr> [--channels D0,D1] [--start-ms <ms>] [--end-ms <ms>] [--delay D0:rising->D1:falling]\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "measure");
            u3la_json_end_object(&j);
            return 0;
        } else if (strcmp(argv[i], "--channels") == 0 && i + 1 < argc) {
            ch_spec = argv[++i];
        } else if (strcmp(argv[i], "--start-ms") == 0 && i + 1 < argc) {
            start_ms = strtod(argv[++i], NULL);
            has_start_ms = true;
        } else if (strcmp(argv[i], "--end-ms") == 0 && i + 1 < argc) {
            end_ms = strtod(argv[++i], NULL);
            has_end_ms = true;
        } else if (strcmp(argv[i], "--delay") == 0 && i + 1 < argc) {
            delay_spec = argv[++i];
        } else if (argv[i][0] != '-' && !sr_path) {
            sr_path = argv[i];
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown or invalid option for measure: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (!sr_path) {
        u3la_emit_error_json("INVALID_ARG", "Usage: u3la-engine measure <file.sr> [options]");
        return 1;
    }

    u3la_sr_meta_t meta;
    char err_msg[256] = {0};
    if (u3la_sr_read_meta(sr_path, &meta, err_msg, sizeof(err_msg)) != 0) {
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }

    uint16_t sel_mask = 0;
    int sel_indices[U3LA_WEU6_LOGIC_CHANNELS];
    int sel_count = 0;
    if (!u3la_sr_parse_channel_list(&meta, ch_spec, &sel_mask, sel_indices, &sel_count,
                                    err_msg, sizeof(err_msg))) {
        u3la_emit_error_json("INVALID_ARG", err_msg);
        return 1;
    }

    meas_ctx_t m;
    memset(&m, 0, sizeof(m));
    m.meta = &meta;
    m.watch_mask = sel_mask;

    if (delay_spec && delay_spec[0]) {
        const char *arrow = strstr(delay_spec, "->");
        if (!arrow || arrow == delay_spec || arrow[2] == '\0') {
            u3la_emit_error_json("INVALID_ARG", "--delay format must be <chA:rising|falling|edge->chB:rising|falling|edge>");
            return 1;
        }
        char left[64];
        size_t llen = (size_t)(arrow - delay_spec);
        if (llen >= sizeof(left)) {
            u3la_emit_error_json("INVALID_ARG", "Invalid --delay left operand");
            return 1;
        }
        memcpy(left, delay_spec, llen);
        left[llen] = '\0';

        if (!parse_edge_spec(&meta, left, &m.delay_ch_a, &m.delay_edge_a) ||
            !parse_edge_spec(&meta, arrow + 2, &m.delay_ch_b, &m.delay_edge_b)) {
            u3la_emit_error_json("INVALID_ARG", "Invalid channel or edge in --delay specification");
            return 1;
        }
        m.has_delay = true;
        m.watch_mask |= (uint16_t)(1U << m.delay_ch_a);
        m.watch_mask |= (uint16_t)(1U << m.delay_ch_b);
    }

    uint64_t win_start = 0, win_end = meta.total_samples;
    u3la_sr_compute_window(&meta, has_start_ms, start_ms, has_end_ms, end_ms, &win_start, &win_end);
    uint64_t win_samples = (win_end > win_start) ? (win_end - win_start) : 0;

    if (u3la_sr_stream_window(sr_path, &meta, win_start, win_end,
                              measure_chunk_cb, &m, err_msg, sizeof(err_msg)) != 0) {
        free(m.delays_ns);
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }

    /* Finalize trailing high samples */
    if (m.started) {
        for (int i = 0; i < sel_count; i++) {
            int ch = sel_indices[i];
            if (m.ch[ch].last_level == 1U && win_end > m.ch[ch].last_edge_sample) {
                m.ch[ch].high_samples += (win_end - m.ch[ch].last_edge_sample);
            }
        }
    }

    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "file", sr_path);
    u3la_json_kv_uint64(&j, "samplerate_hz", meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_start_ms", (double)win_start * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_end_ms", (double)win_end * 1000.0 / (double)meta.samplerate_hz);

    u3la_json_key(&j, "channels");
    u3la_json_begin_array(&j);
    for (int i = 0; i < sel_count; i++) {
        int ch = sel_indices[i];
        const meas_ch_t *st = &m.ch[ch];
        double duty = (win_samples > 0)
            ? (100.0 * (double)st->high_samples / (double)win_samples) : 0.0;
        double freq_hz = (st->period.count > 0 && st->period.sum_ns > 0.0)
            ? (1e9 / (st->period.sum_ns / (double)st->period.count)) : 0.0;

        u3la_json_begin_object(&j);
        u3la_json_kv_string(&j, "channel", meta.probe_names[ch]);
        u3la_json_kv_uint64(&j, "edges", st->edges);
        u3la_json_kv_uint64(&j, "rising_edges", st->rising_edges);
        u3la_json_kv_uint64(&j, "falling_edges", st->falling_edges);
        u3la_json_kv_double(&j, "duty_cycle_pct", duty);
        emit_stat_agg(&j, "high_pulse_ns", &st->high_pulse);
        emit_stat_agg(&j, "low_pulse_ns", &st->low_pulse);
        emit_stat_agg(&j, "period_ns", &st->period);
        u3la_json_kv_double(&j, "freq_hz", freq_hz);
        u3la_json_end_object(&j);
    }
    u3la_json_end_array(&j);

    if (m.has_delay) {
        u3la_json_key(&j, "delay");
        u3la_json_begin_object(&j);
        u3la_json_kv_string(&j, "spec", delay_spec);
        u3la_json_kv_uint64(&j, "pairs", (uint64_t)m.delay_count);
        if (m.delay_count > 0) {
            qsort(m.delays_ns, m.delay_count, sizeof(double), cmp_double_asc);
            double sum = 0.0;
            for (size_t k = 0; k < m.delay_count; k++) sum += m.delays_ns[k];
            double p50 = (m.delay_count % 2 == 1)
                ? m.delays_ns[m.delay_count / 2]
                : 0.5 * (m.delays_ns[m.delay_count / 2 - 1] + m.delays_ns[m.delay_count / 2]);

            u3la_json_key(&j, "delay_ns");
            u3la_json_begin_object(&j);
            u3la_json_kv_double(&j, "min", m.delays_ns[0]);
            u3la_json_kv_double(&j, "avg", sum / (double)m.delay_count);
            u3la_json_kv_double(&j, "p50", p50);
            u3la_json_kv_double(&j, "max", m.delays_ns[m.delay_count - 1]);
            u3la_json_end_object(&j);
        } else {
            u3la_json_kv_null(&j, "delay_ns");
        }
        u3la_json_end_object(&j);
    }

    u3la_json_end_object(&j);
    fflush(stdout);
    free(m.delays_ns);
    return 0;
}
