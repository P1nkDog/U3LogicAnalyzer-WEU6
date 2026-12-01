#include "u3la.h"

#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DISCOVER_MAX_PULSES_PER_CH 64
#define DISCOVER_MAX_BURSTS        20
#define DISCOVER_MAX_CANDIDATES    64

typedef struct {
    bool initialized;
    uint8_t initial_level;
    uint8_t last_level;
    uint64_t last_edge_sample;
    uint64_t edges;
    uint64_t high_samples;
    bool has_pulse;
    uint64_t min_pulse_samples;
    uint64_t max_pulse_samples;
    uint64_t burst_count;
    uint64_t pulses[DISCOVER_MAX_PULSES_PER_CH];
    int pulse_count;
} disc_ch_t;

typedef struct {
    uint64_t start_sample;
    uint64_t end_sample;
    uint16_t active_mask;
} disc_burst_t;

typedef struct {
    const u3la_sr_meta_t *meta;
    uint64_t win_start;
    uint64_t win_samples;
    uint64_t burst_gap_samples;
    uint64_t ch_burst_gap_samples;

    bool started;
    uint16_t prev_word;
    disc_ch_t ch[U3LA_WEU6_LOGIC_CHANNELS];

    /* Pairwise correlation matrices updated only on edges (O(edges)) */
    uint64_t i2c_starts[U3LA_WEU6_LOGIC_CHANNELS][U3LA_WEU6_LOGIC_CHANNELS];
    uint64_t i2c_stops[U3LA_WEU6_LOGIC_CHANNELS][U3LA_WEU6_LOGIC_CHANNELS];
    uint64_t i2c_data_edges[U3LA_WEU6_LOGIC_CHANNELS][U3LA_WEU6_LOGIC_CHANNELS];
    uint64_t low_during_edge[U3LA_WEU6_LOGIC_CHANNELS][U3LA_WEU6_LOGIC_CHANNELS];

    /* Causal global burst timeline */
    bool in_burst;
    disc_burst_t cur_burst;
    disc_burst_t bursts[DISCOVER_MAX_BURSTS];
    int burst_count;
} disc_ctx_t;

typedef struct {
    char protocol[16];
    double confidence;
    char channels_desc[128];
    char details[256];
} proto_cand_t;

static int cmp_cand_desc(const void *a, const void *b)
{
    const proto_cand_t *ca = (const proto_cand_t *)a;
    const proto_cand_t *cb = (const proto_cand_t *)b;
    if (cb->confidence > ca->confidence) return 1;
    if (cb->confidence < ca->confidence) return -1;
    return 0;
}

static void flush_global_burst(disc_ctx_t *d)
{
    if (!d->in_burst)
        return;
    if (d->burst_count < DISCOVER_MAX_BURSTS) {
        d->bursts[d->burst_count++] = d->cur_burst;
    }
    d->in_burst = false;
}

static int discover_chunk_cb(uint64_t chunk_start,
                             const uint8_t *data,
                             uint64_t num_samples,
                             uint8_t unitsize,
                             void *user_data)
{
    disc_ctx_t *d = (disc_ctx_t *)user_data;
    const int nch = (int)d->meta->total_probes;
    const uint16_t ch_mask = (nch >= 16) ? 0xFFFFU : (uint16_t)((1U << nch) - 1U);

    for (uint64_t s = 0; s < num_samples; s++) {
        uint16_t word = data[s * unitsize];
        if (unitsize >= 2) {
            word |= (uint16_t)((uint16_t)data[s * unitsize + 1] << 8);
        }
        word &= ch_mask;

        uint64_t abs_idx = chunk_start + s;
        if (!d->started) {
            d->prev_word = word;
            for (int ch = 0; ch < nch; ch++) {
                uint8_t lvl = (uint8_t)((word >> ch) & 1U);
                d->ch[ch].initialized = true;
                d->ch[ch].initial_level = lvl;
                d->ch[ch].last_level = lvl;
                d->ch[ch].last_edge_sample = abs_idx;
            }
            d->started = true;
            continue;
        }

        uint16_t diff = (uint16_t)((word ^ d->prev_word) & ch_mask);
        if (diff == 0)
            continue;

        /* Update global causal burst timeline */
        if (!d->in_burst) {
            d->in_burst = true;
            d->cur_burst.start_sample = abs_idx;
            d->cur_burst.end_sample = abs_idx;
            d->cur_burst.active_mask = diff;
        } else if (abs_idx - d->cur_burst.end_sample > d->burst_gap_samples) {
            flush_global_burst(d);
            d->in_burst = true;
            d->cur_burst.start_sample = abs_idx;
            d->cur_burst.end_sample = abs_idx;
            d->cur_burst.active_mask = diff;
        } else {
            d->cur_burst.end_sample = abs_idx;
            d->cur_burst.active_mask |= diff;
        }

        uint16_t rem = diff;
        while (rem) {
            int ch = __builtin_ctz((unsigned int)rem);
            rem &= (uint16_t)(rem - 1U);

            disc_ch_t *st = &d->ch[ch];
            uint64_t run = abs_idx - st->last_edge_sample;
            if (st->last_level == 1U) {
                st->high_samples += run;
            }

            if (st->edges == 0) {
                st->burst_count = 1;
            } else {
                if (run > d->ch_burst_gap_samples ||
                    (st->has_pulse && st->min_pulse_samples > 0 && run > 50ULL * st->min_pulse_samples)) {
                    st->burst_count++;
                }
                if (!st->has_pulse || run < st->min_pulse_samples) {
                    st->min_pulse_samples = run;
                }
                if (!st->has_pulse || run > st->max_pulse_samples) {
                    st->max_pulse_samples = run;
                }
                st->has_pulse = true;
                if (st->pulse_count < DISCOVER_MAX_PULSES_PER_CH) {
                    st->pulses[st->pulse_count++] = run;
                }
            }

            uint8_t new_lvl = (uint8_t)(st->last_level ^ 1U);
            st->edges++;
            st->last_level = new_lvl;
            st->last_edge_sample = abs_idx;

            /* Pairwise protocol evidence (only when ch flips) */
            for (int other = 0; other < nch; other++) {
                if (other == ch) continue;
                bool other_flipped = (diff & (uint16_t)(1U << other)) != 0;
                uint8_t other_post = (uint8_t)((word >> other) & 1U);
                if (other_post == 0U) {
                    d->low_during_edge[ch][other]++;
                    d->i2c_data_edges[other][ch]++;
                } else if (!other_flipped) {
                    /* other stayed stably HIGH while ch flipped: START (falling) / STOP (rising) */
                    if (new_lvl == 0U) {
                        d->i2c_starts[other][ch]++;
                    } else {
                        d->i2c_stops[other][ch]++;
                    }
                }
            }
        }
        d->prev_word = word;
    }

    return 0;
}

static const char *classify_role(const disc_ctx_t *d, int ch)
{
    const disc_ch_t *st = &d->ch[ch];
    if (st->edges == 0) {
        return (st->initialized && st->initial_level) ? "stuck_high" : "stuck_low";
    }

    /* Check if channel acts as a low-active CS/gate enveloping another active channel */
    int nch = (int)d->meta->total_probes;
    if (st->edges <= 16) {
        for (int other = 0; other < nch; other++) {
            if (other == ch) continue;
            if (d->ch[other].edges >= 16 &&
                d->low_during_edge[other][ch] * 10 >= d->ch[other].edges * 8) {
                return "cs_or_gate_candidate";
            }
        }
        return "int_or_reset_candidate";
    }

    /* Clock candidate: many edges and majority of pulses close to min_pulse */
    if (st->edges >= 16 && st->has_pulse && st->min_pulse_samples > 0) {
        int near_min = 0;
        for (int i = 0; i < st->pulse_count; i++) {
            if (st->pulses[i] <= st->min_pulse_samples * 2) {
                near_min++;
            }
        }
        if (st->pulse_count > 0 && near_min * 10 >= st->pulse_count * 7) {
            return "clock_candidate";
        }
    }

    return "data_candidate";
}

int u3la_cmd_discover(int argc, char **argv)
{
    const char *sr_path = NULL;
    bool has_start_ms = false, has_end_ms = false;
    double start_ms = 0.0, end_ms = 0.0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "Usage: u3la-engine discover <file.sr> [--start-ms <ms>] [--end-ms <ms>]\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "discover");
            u3la_json_end_object(&j);
            return 0;
        } else if (strcmp(argv[i], "--start-ms") == 0 && i + 1 < argc) {
            start_ms = strtod(argv[++i], NULL);
            has_start_ms = true;
        } else if (strcmp(argv[i], "--end-ms") == 0 && i + 1 < argc) {
            end_ms = strtod(argv[++i], NULL);
            has_end_ms = true;
        } else if (argv[i][0] != '-' && !sr_path) {
            sr_path = argv[i];
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown or invalid option for discover: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (!sr_path) {
        u3la_emit_error_json("INVALID_ARG", "Usage: u3la-engine discover <file.sr> [--start-ms <ms>] [--end-ms <ms>]");
        return 1;
    }

    u3la_sr_meta_t meta;
    char err_msg[256] = {0};
    if (u3la_sr_read_meta(sr_path, &meta, err_msg, sizeof(err_msg)) != 0) {
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }

    uint64_t win_start = 0, win_end = meta.total_samples;
    u3la_sr_compute_window(&meta, has_start_ms, start_ms, has_end_ms, end_ms, &win_start, &win_end);

    disc_ctx_t d;
    memset(&d, 0, sizeof(d));
    d.meta = &meta;
    d.win_start = win_start;
    d.win_samples = (win_end > win_start) ? (win_end - win_start) : 0;
    /* 100 us global burst separation for clear causal timelines; 1 ms per-channel burst separation */
    d.burst_gap_samples = (meta.samplerate_hz >= 10000ULL) ? (meta.samplerate_hz / 10000ULL) : 1ULL;
    d.ch_burst_gap_samples = (meta.samplerate_hz >= 1000ULL) ? (meta.samplerate_hz / 1000ULL) : 1ULL;

    if (u3la_sr_stream_window(sr_path, &meta, win_start, win_end,
                              discover_chunk_cb, &d, err_msg, sizeof(err_msg)) != 0) {
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }
    flush_global_burst(&d);

    /* Finalize trailing high samples */
    int nch = (int)meta.total_probes;
    if (d.started) {
        for (int ch = 0; ch < nch; ch++) {
            disc_ch_t *st = &d.ch[ch];
            if (st->last_level == 1U && win_end > st->last_edge_sample) {
                st->high_samples += (win_end - st->last_edge_sample);
            }
        }
    }

    /* Compute idle levels & role guesses */
    uint8_t idle_level[U3LA_WEU6_LOGIC_CHANNELS] = {0};
    const char *roles[U3LA_WEU6_LOGIC_CHANNELS];
    for (int ch = 0; ch < nch; ch++) {
        double duty = (d.win_samples > 0)
            ? (100.0 * (double)d.ch[ch].high_samples / (double)d.win_samples) : 0.0;
        idle_level[ch] = (duty >= 50.0) ? 1U : 0U;
        roles[ch] = classify_role(&d, ch);
    }

    /* Score protocol candidates (I2C, SPI, UART) */
    proto_cand_t cands[DISCOVER_MAX_CANDIDATES];
    int ncand = 0;

    /* 1. I2C candidates */
    for (int scl = 0; scl < nch; scl++) {
        if (d.ch[scl].edges < 16 || idle_level[scl] != 1U) continue;
        for (int sda = 0; sda < nch; sda++) {
            if (sda == scl || d.ch[sda].edges < 4 || idle_level[sda] != 1U) continue;
            uint64_t starts = d.i2c_starts[scl][sda];
            uint64_t stops = d.i2c_stops[scl][sda];
            uint64_t data_e = d.i2c_data_edges[scl][sda];
            if (starts >= 1 && stops >= 1 && data_e >= 4 && d.ch[scl].edges >= d.ch[sda].edges) {
                double pair_ratio = (double)(starts < stops ? starts : stops) /
                                    (double)(starts > stops ? starts : stops);
                double data_ratio = (double)data_e / (double)(data_e + starts + stops);
                double conf = 0.45 + 0.25 * pair_ratio + 0.20 * data_ratio;
                if (d.ch[scl].edges >= 2 * data_e) conf += 0.08;
                if (conf > 0.99) conf = 0.99;

                double scl_hz = (d.ch[scl].has_pulse && d.ch[scl].min_pulse_samples > 0)
                    ? ((double)meta.samplerate_hz / (2.0 * (double)d.ch[scl].min_pulse_samples)) : 0.0;

                if (ncand < DISCOVER_MAX_CANDIDATES) {
                    proto_cand_t *c = &cands[ncand++];
                    snprintf(c->protocol, sizeof(c->protocol), "i2c");
                    c->confidence = conf;
                    snprintf(c->channels_desc, sizeof(c->channels_desc),
                             "scl=%s,sda=%s", meta.probe_names[scl], meta.probe_names[sda]);
                    snprintf(c->details, sizeof(c->details),
                             "starts=%" PRIu64 ", stops=%" PRIu64 ", data_edges=%" PRIu64 ", est_scl_hz=%.0f",
                             starts, stops, data_e, scl_hz);
                }
            }
        }
    }

    /* 2. SPI candidates */
    for (int sclk = 0; sclk < nch; sclk++) {
        if (strcmp(roles[sclk], "clock_candidate") != 0 || d.ch[sclk].edges < 16) continue;
        int best_cs = -1;
        for (int cs = 0; cs < nch; cs++) {
            if (cs == sclk) continue;
            if (d.ch[cs].edges >= 2 && d.ch[cs].edges <= d.ch[sclk].edges / 8 &&
                d.low_during_edge[sclk][cs] * 10 >= d.ch[sclk].edges * 8) {
                best_cs = cs;
                break;
            }
        }
        if (best_cs < 0) continue;
        for (int mosi = 0; mosi < nch; mosi++) {
            if (mosi == sclk || mosi == best_cs || d.ch[mosi].edges < 4) continue;
            /* Ensure mosi is active while cs is low */
            if (d.low_during_edge[mosi][best_cs] * 10 >= d.ch[mosi].edges * 7) {
                double sclk_hz = (d.ch[sclk].has_pulse && d.ch[sclk].min_pulse_samples > 0)
                    ? ((double)meta.samplerate_hz / (2.0 * (double)d.ch[sclk].min_pulse_samples)) : 0.0;
                if (ncand < DISCOVER_MAX_CANDIDATES) {
                    proto_cand_t *c = &cands[ncand++];
                    snprintf(c->protocol, sizeof(c->protocol), "spi");
                    c->confidence = 0.78;
                    snprintf(c->channels_desc, sizeof(c->channels_desc),
                             "clk=%s,mosi=%s,cs=%s",
                             meta.probe_names[sclk], meta.probe_names[mosi], meta.probe_names[best_cs]);
                    snprintf(c->details, sizeof(c->details),
                             "est_sclk_hz=%.0f, sclk_edges=%" PRIu64, sclk_hz, d.ch[sclk].edges);
                }
            }
        }
    }

    /* 3. UART candidates */
    static const uint64_t std_bauds[] = {
        9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000
    };
    const size_t n_bauds = sizeof(std_bauds) / sizeof(std_bauds[0]);

    for (int ch = 0; ch < nch; ch++) {
        const disc_ch_t *st = &d.ch[ch];
        if (st->edges < 6 || idle_level[ch] != 1U || !st->has_pulse || st->min_pulse_samples == 0)
            continue;
        if (strcmp(roles[ch], "clock_candidate") == 0)
            continue;

        double min_pulse_ns = (double)st->min_pulse_samples * 1e9 / (double)meta.samplerate_hz;
        double sample_ns = 1e9 / (double)meta.samplerate_hz;

        uint64_t matched_baud = 0;
        double best_rel_err = 1.0;
        for (size_t b = 0; b < n_bauds; b++) {
            double bit_ns = 1e9 / (double)std_bauds[b];
            double tol_ns = fmax(0.055 * bit_ns, sample_ns * 1.05);
            double err_ns = fabs(min_pulse_ns - bit_ns);
            if (err_ns <= tol_ns) {
                double rel_err = err_ns / bit_ns;
                if (rel_err < best_rel_err) {
                    best_rel_err = rel_err;
                    matched_baud = std_bauds[b];
                }
            }
        }
        /* Also check if min_pulse is 2x bit period (e.g. no 1-bit pulse occurred) */
        if (matched_baud == 0) {
            for (size_t b = 0; b < n_bauds; b++) {
                double bit2_ns = 2e9 / (double)std_bauds[b];
                double tol_ns = fmax(0.055 * bit2_ns, sample_ns * 1.05);
                double err_ns = fabs(min_pulse_ns - bit2_ns);
                if (err_ns <= tol_ns) {
                    double rel_err = err_ns / bit2_ns;
                    if (rel_err < best_rel_err) {
                        best_rel_err = rel_err;
                        matched_baud = std_bauds[b];
                    }
                }
            }
        }
        if (matched_baud == 0)
            continue;

        /* Verify integer-multiple bit alignment across recorded pulses */
        double bit_samples = (double)meta.samplerate_hz / (double)matched_baud;
        int checked = 0, aligned = 0;
        for (int i = 0; i < st->pulse_count; i++) {
            double mult = (double)st->pulses[i] / bit_samples;
            if (mult > 10.5) continue; /* skip inter-byte idle gaps */
            checked++;
            double nearest = round(mult);
            if (nearest >= 1.0 && fabs(mult - nearest) <= 0.22) {
                aligned++;
            }
        }
        if (checked >= 4 && (double)aligned / (double)checked >= 0.80) {
            double ratio = (double)aligned / (double)checked;
            double conf = 0.62 + 0.33 * ratio - best_rel_err;
            if (conf > 0.96) conf = 0.96;
            if (ncand < DISCOVER_MAX_CANDIDATES) {
                proto_cand_t *c = &cands[ncand++];
                snprintf(c->protocol, sizeof(c->protocol), "uart");
                c->confidence = conf;
                snprintf(c->channels_desc, sizeof(c->channels_desc), "rx=%s", meta.probe_names[ch]);
                snprintf(c->details, sizeof(c->details),
                         "est_baud=%" PRIu64 ", bit_aligned=%d/%d, edges=%" PRIu64,
                         matched_baud, aligned, checked, st->edges);
            }
        }
    }

    if (ncand > 1) {
        qsort(cands, (size_t)ncand, sizeof(proto_cand_t), cmp_cand_desc);
    }

    /* Emit JSON */
    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "file", sr_path);
    u3la_json_kv_uint64(&j, "samplerate_hz", meta.samplerate_hz);
    u3la_json_kv_uint64(&j, "total_samples", meta.total_samples);
    u3la_json_kv_double(&j, "window_start_ms", (double)win_start * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_end_ms", (double)win_end * 1000.0 / (double)meta.samplerate_hz);

    u3la_json_key(&j, "channels");
    u3la_json_begin_array(&j);
    for (int ch = 0; ch < nch; ch++) {
        const disc_ch_t *st = &d.ch[ch];
        double duty = (d.win_samples > 0)
            ? (100.0 * (double)st->high_samples / (double)d.win_samples) : 0.0;
        double est_freq = (st->edges >= 2 && d.win_samples > 0)
            ? (((double)st->edges / 2.0) * ((double)meta.samplerate_hz / (double)d.win_samples)) : 0.0;

        u3la_json_begin_object(&j);
        u3la_json_kv_string(&j, "channel", meta.probe_names[ch]);
        u3la_json_kv_uint64(&j, "initial_level", st->initialized ? st->initial_level : 0);
        u3la_json_kv_uint64(&j, "edges", st->edges);
        u3la_json_kv_double(&j, "duty_cycle_pct", duty);
        if (st->has_pulse) {
            u3la_json_kv_double(&j, "min_pulse_ns",
                                (double)st->min_pulse_samples * 1e9 / (double)meta.samplerate_hz);
            u3la_json_kv_double(&j, "max_pulse_ns",
                                (double)st->max_pulse_samples * 1e9 / (double)meta.samplerate_hz);
        } else {
            u3la_json_kv_null(&j, "min_pulse_ns");
            u3la_json_kv_null(&j, "max_pulse_ns");
        }
        u3la_json_kv_double(&j, "est_freq_hz", est_freq);
        u3la_json_kv_uint64(&j, "burst_count", st->burst_count);
        u3la_json_kv_uint64(&j, "idle_level", idle_level[ch]);
        u3la_json_kv_string(&j, "role_guess", roles[ch]);
        u3la_json_end_object(&j);
    }
    u3la_json_end_array(&j);

    /* Top 5 protocol candidates */
    u3la_json_key(&j, "protocol_candidates");
    u3la_json_begin_array(&j);
    int top_n = (ncand > 5) ? 5 : ncand;
    for (int i = 0; i < top_n; i++) {
        u3la_json_begin_object(&j);
        u3la_json_kv_string(&j, "protocol", cands[i].protocol);
        u3la_json_kv_double(&j, "confidence", cands[i].confidence);
        u3la_json_kv_string(&j, "channels", cands[i].channels_desc);
        u3la_json_kv_string(&j, "details", cands[i].details);
        u3la_json_end_object(&j);
    }
    u3la_json_end_array(&j);

    /* Causal burst timeline (up to 20) */
    u3la_json_key(&j, "burst_timeline");
    u3la_json_begin_array(&j);
    for (int i = 0; i < d.burst_count; i++) {
        u3la_json_begin_object(&j);
        u3la_json_kv_double(&j, "start_ms",
                            (double)d.bursts[i].start_sample * 1000.0 / (double)meta.samplerate_hz);
        u3la_json_kv_double(&j, "end_ms",
                            (double)d.bursts[i].end_sample * 1000.0 / (double)meta.samplerate_hz);
        u3la_json_key(&j, "active_channels");
        u3la_json_begin_array(&j);
        for (int ch = 0; ch < nch; ch++) {
            if (d.bursts[i].active_mask & (uint16_t)(1U << ch)) {
                u3la_json_string(&j, meta.probe_names[ch]);
            }
        }
        u3la_json_end_array(&j);
        u3la_json_end_object(&j);
    }
    u3la_json_end_array(&j);

    u3la_json_end_object(&j);
    fflush(stdout);
    return 0;
}
