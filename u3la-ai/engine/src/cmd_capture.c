#include "u3la.h"

#include <ctype.h>
#include <glib/gstdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

typedef struct {
    bool initialized;
    uint8_t initial_level;
    uint8_t last_level;
    uint64_t last_edge_sample;
    uint64_t edges;
    uint64_t high_samples;
    bool has_complete_pulse;
    uint64_t min_pulse_samples;
} logic_ch_stat_t;

typedef struct {
    uint64_t samples;
    double min_v;
    double max_v;
    double sum_v;
    double sum_sq_v;
} analog_stat_t;

typedef struct {
    u3la_mode_t mode;
    uint8_t num_logic_channels;
    uint64_t samplerate;
    const struct sr_output *srzip_out;
    bool output_error;

    bool got_first_packet;
    int64_t qpc_first_packet;
    bool triggered;
    bool ended;

    bool logic_started;
    uint16_t prev_word;
    uint64_t total_logic_samples;
    logic_ch_stat_t ch[U3LA_WEU6_LOGIC_CHANNELS];

    bool has_keep_mask;
    uint16_t keep_mask;
    uint8_t *masked_buf;
    size_t masked_buf_cap;

    analog_stat_t analog;
    float *analog_tmp;
    size_t analog_tmp_cap;
} capture_ctx_t;

static int64_t get_qpc_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return (int64_t)li.QuadPart;
#else
    return (int64_t)g_get_monotonic_time();
#endif
}

static int64_t get_qpc_freq(void)
{
#ifdef _WIN32
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    return (int64_t)li.QuadPart;
#else
    return 1000000LL;
#endif
}

/* O(edges) XOR edge fast-path logic packet processor */
static void process_logic_packet(capture_ctx_t *c, const struct sr_datafeed_logic *logic)
{
    if (!logic || !logic->data || logic->unitsize == 0 || logic->length == 0)
        return;

    const uint8_t *bytes = (const uint8_t *)logic->data;
    const size_t unitsize = logic->unitsize;
    const uint64_t nsamples = logic->length / unitsize;
    const int nch = c->num_logic_channels;
    const uint16_t ch_mask = (nch >= 16) ? 0xFFFFU : (uint16_t)((1U << nch) - 1U);
    const uint64_t base_sample = c->total_logic_samples;

    for (uint64_t s = 0; s < nsamples; s++) {
        uint16_t word = bytes[s * unitsize];
        if (unitsize >= 2) {
            word |= (uint16_t)((uint16_t)bytes[s * unitsize + 1] << 8);
        }

        if (!c->logic_started) {
            c->prev_word = word;
            for (int ch = 0; ch < nch; ch++) {
                uint8_t lvl = (uint8_t)((word >> ch) & 1U);
                logic_ch_stat_t *st = &c->ch[ch];
                st->initialized = true;
                st->initial_level = lvl;
                st->last_level = lvl;
                st->last_edge_sample = 0;
            }
            c->logic_started = true;
            continue;
        }

        uint16_t diff = (uint16_t)((word ^ c->prev_word) & ch_mask);
        if (diff == 0)
            continue;

        uint64_t abs_idx = base_sample + s;
        while (diff) {
            int ch = __builtin_ctz((unsigned int)diff);
            diff &= (uint16_t)(diff - 1U);

            logic_ch_stat_t *st = &c->ch[ch];
            uint64_t run = abs_idx - st->last_edge_sample;
            if (st->last_level == 1U) {
                st->high_samples += run;
            }
            st->edges++;
            if (st->edges >= 2 && (!st->has_complete_pulse || run < st->min_pulse_samples)) {
                st->min_pulse_samples = run;
                st->has_complete_pulse = true;
            }
            st->last_level ^= 1U;
            st->last_edge_sample = abs_idx;
        }
        c->prev_word = word;
    }

    c->total_logic_samples += nsamples;
}

static void finalize_logic_stats(capture_ctx_t *c)
{
    if (!c->logic_started)
        return;

    const int nch = c->num_logic_channels;
    for (int ch = 0; ch < nch; ch++) {
        logic_ch_stat_t *st = &c->ch[ch];
        if (st->last_level == 1U && c->total_logic_samples > st->last_edge_sample) {
            st->high_samples += (c->total_logic_samples - st->last_edge_sample);
        }
    }
}

static void process_analog_packet(capture_ctx_t *c, const struct sr_datafeed_analog *analog)
{
    if (!analog || analog->num_samples == 0)
        return;

    size_t nch = g_slist_length(analog->meaning->channels);
    if (nch == 0)
        nch = 1;
    size_t total_floats = (size_t)analog->num_samples * nch;

    if (total_floats > c->analog_tmp_cap) {
        float *nb = (float *)realloc(c->analog_tmp, total_floats * sizeof(float));
        if (!nb)
            return;
        c->analog_tmp = nb;
        c->analog_tmp_cap = total_floats;
    }

    if (sr_analog_to_float(analog, c->analog_tmp) != SR_OK)
        return;

    for (size_t i = 0; i < total_floats; i++) {
        double v = (double)c->analog_tmp[i];
        if (c->analog.samples == 0) {
            c->analog.min_v = v;
            c->analog.max_v = v;
        } else {
            if (v < c->analog.min_v) c->analog.min_v = v;
            if (v > c->analog.max_v) c->analog.max_v = v;
        }
        c->analog.sum_v += v;
        c->analog.sum_sq_v += v * v;
        c->analog.samples++;
    }
}

static void datafeed_cb(const struct sr_dev_inst *sdi,
                        const struct sr_datafeed_packet *packet,
                        void *cb_data)
{
    (void)sdi;
    capture_ctx_t *c = (capture_ctx_t *)cb_data;
    if (!c || !packet)
        return;

    if (packet->type == SR_DF_LOGIC || packet->type == SR_DF_ANALOG) {
        if (!c->got_first_packet) {
            c->qpc_first_packet = get_qpc_now();
            c->got_first_packet = true;
        }
    }

    const struct sr_datafeed_packet *out_packet = packet;
    struct sr_datafeed_packet masked_pkt;
    struct sr_datafeed_logic masked_logic;

    switch (packet->type) {
    case SR_DF_LOGIC: {
        const struct sr_datafeed_logic *logic = (const struct sr_datafeed_logic *)packet->payload;
        if (c->has_keep_mask && logic && logic->data && logic->unitsize > 0 && logic->length > 0) {
            if (logic->length > c->masked_buf_cap) {
                uint8_t *nb = (uint8_t *)realloc(c->masked_buf, logic->length);
                if (!nb) {
                    c->output_error = true;
                    return;
                }
                c->masked_buf = nb;
                c->masked_buf_cap = logic->length;
            }
            const uint8_t *src = (const uint8_t *)logic->data;
            uint8_t *dst = c->masked_buf;
            const size_t len = logic->length;
            const size_t unitsize = logic->unitsize;
            const uint8_t m_lo = (uint8_t)(c->keep_mask & 0xFFU);
            const uint8_t m_hi = (uint8_t)((c->keep_mask >> 8) & 0xFFU);
            if (unitsize == 1) {
                for (size_t i = 0; i < len; i++) {
                    dst[i] = (uint8_t)(src[i] & m_lo);
                }
            } else if (unitsize == 2) {
                const size_t nsamples = len / 2;
                for (size_t s = 0; s < nsamples; s++) {
                    dst[s * 2] = (uint8_t)(src[s * 2] & m_lo);
                    dst[s * 2 + 1] = (uint8_t)(src[s * 2 + 1] & m_hi);
                }
            } else {
                const size_t nsamples = len / unitsize;
                for (size_t s = 0; s < nsamples; s++) {
                    const size_t off = s * unitsize;
                    dst[off] = (uint8_t)(src[off] & m_lo);
                    dst[off + 1] = (uint8_t)(src[off + 1] & m_hi);
                    for (size_t b = 2; b < unitsize; b++) {
                        dst[off + b] = 0;
                    }
                }
            }
            masked_logic = *logic;
            masked_logic.data = c->masked_buf;
            masked_pkt = *packet;
            masked_pkt.payload = &masked_logic;
            out_packet = &masked_pkt;
            process_logic_packet(c, &masked_logic);
        } else {
            process_logic_packet(c, logic);
        }
        break;
    }
    case SR_DF_ANALOG:
        process_analog_packet(c, (const struct sr_datafeed_analog *)packet->payload);
        break;
    case SR_DF_TRIGGER:
        c->triggered = true;
        break;
    case SR_DF_END:
        c->ended = true;
        break;
    default:
        break;
    }

    if (c->srzip_out && !c->output_error) {
        GString *out_buf = NULL;
        if (sr_output_send(c->srzip_out, out_packet, &out_buf) != SR_OK) {
            c->output_error = true;
        }
        if (out_buf) {
            g_string_free(out_buf, TRUE);
        }
    }
}

static int parse_trigger_match(const char *name)
{
    if (g_ascii_strcasecmp(name, "rising") == 0)  return SR_TRIGGER_RISING;
    if (g_ascii_strcasecmp(name, "falling") == 0) return SR_TRIGGER_FALLING;
    if (g_ascii_strcasecmp(name, "edge") == 0)    return SR_TRIGGER_EDGE;
    if (g_ascii_strcasecmp(name, "high") == 0 || strcmp(name, "1") == 0) return SR_TRIGGER_ONE;
    if (g_ascii_strcasecmp(name, "low") == 0  || strcmp(name, "0") == 0) return SR_TRIGGER_ZERO;
    return -1;
}

static struct sr_channel *find_channel_by_name(const struct sr_dev_inst *sdi, const char *name)
{
    for (GSList *l = sr_dev_inst_channels_get(sdi); l; l = l->next) {
        struct sr_channel *ch = (struct sr_channel *)l->data;
        if (ch && ch->name && g_ascii_strcasecmp(ch->name, name) == 0) {
            return ch;
        }
    }
    return NULL;
}

static struct sr_trigger *build_trigger(const struct sr_dev_inst *sdi,
                                        const char *spec,
                                        uint8_t enabled_channels,
                                        char *err_msg, size_t err_msg_sz)
{
    if (!spec || !spec[0])
        return NULL;

    struct sr_trigger *trig = sr_trigger_new("u3la_trig");
    if (!trig) {
        snprintf(err_msg, err_msg_sz, "Failed to allocate trigger");
        return NULL;
    }
    struct sr_trigger_stage *stage = sr_trigger_stage_add(trig);

    char **tokens = g_strsplit(spec, ",", -1);
    int added = 0;
    for (int i = 0; tokens && tokens[i]; i++) {
        char *tok = g_strstrip(tokens[i]);
        if (!tok[0])
            continue;
        char *colon = strchr(tok, ':');
        if (!colon || colon == tok || colon[1] == '\0') {
            snprintf(err_msg, err_msg_sz, "Invalid trigger spec '%s' (expected D0:rising|falling|edge|high|low)", tok);
            g_strfreev(tokens);
            sr_trigger_free(trig);
            return NULL;
        }
        *colon = '\0';
        const char *ch_name = tok;
        const char *cond_name = colon + 1;

        int match = parse_trigger_match(cond_name);
        if (match < 0) {
            snprintf(err_msg, err_msg_sz, "Unknown trigger condition '%s' (expected rising|falling|edge|high|low)", cond_name);
            g_strfreev(tokens);
            sr_trigger_free(trig);
            return NULL;
        }

        struct sr_channel *ch = find_channel_by_name(sdi, ch_name);
        if (!ch || ch->type != SR_CHANNEL_LOGIC) {
            snprintf(err_msg, err_msg_sz, "Unknown logic channel '%s' in trigger spec", ch_name);
            g_strfreev(tokens);
            sr_trigger_free(trig);
            return NULL;
        }
        if (ch->index >= (int)enabled_channels) {
            snprintf(err_msg, err_msg_sz, "Trigger channel '%s' is disabled in %u-channel mode", ch_name, (unsigned)enabled_channels);
            g_strfreev(tokens);
            sr_trigger_free(trig);
            return NULL;
        }

        if (sr_trigger_match_add(stage, ch, match, 0.0f) != SR_OK) {
            snprintf(err_msg, err_msg_sz, "Failed to add trigger match on '%s'", ch_name);
            g_strfreev(tokens);
            sr_trigger_free(trig);
            return NULL;
        }
        added++;
    }
    g_strfreev(tokens);

    if (added == 0) {
        snprintf(err_msg, err_msg_sz, "Empty trigger specification");
        sr_trigger_free(trig);
        return NULL;
    }
    return trig;
}

static bool parse_keep_channels(const char *spec,
                                uint8_t enabled_channels,
                                uint16_t *out_mask,
                                char *err_msg, size_t err_msg_sz)
{
    if (!spec || !spec[0]) {
        snprintf(err_msg, err_msg_sz, "--keep-channels cannot be empty");
        return false;
    }

    uint16_t mask = 0;
    int count = 0;
    char **tokens = g_strsplit(spec, ",", -1);
    for (int i = 0; tokens && tokens[i]; i++) {
        char *tok = g_strstrip(tokens[i]);
        if (!tok[0])
            continue;
        const char *num_str = tok;
        if (tok[0] == 'D' || tok[0] == 'd') {
            num_str = tok + 1;
        }
        if (!num_str[0]) {
            snprintf(err_msg, err_msg_sz, "Invalid channel '%s' in --keep-channels", tok);
            g_strfreev(tokens);
            return false;
        }
        char *endp = NULL;
        long idx = strtol(num_str, &endp, 10);
        if (!endp || *endp != '\0' || idx < 0 || idx >= (long)enabled_channels) {
            snprintf(err_msg, err_msg_sz,
                     "Channel '%s' out of range for %u-channel mode (expected D0..D%u)",
                     tok, (unsigned)enabled_channels, (unsigned)(enabled_channels - 1));
            g_strfreev(tokens);
            return false;
        }
        mask |= (uint16_t)(1U << (unsigned)idx);
        count++;
    }
    g_strfreev(tokens);

    if (count == 0) {
        snprintf(err_msg, err_msg_sz, "--keep-channels specified no valid channels");
        return false;
    }
    *out_mask = mask;
    return true;
}

int u3la_cmd_capture(struct sr_context *ctx, int argc, char **argv)
{
    const char *driver_name = U3LA_DRIVER_NAME;
    const char *conn_spec = NULL;
    const char *output_path = NULL;
    const char *trigger_spec = NULL;
    const char *keep_channels_spec = NULL;
    u3la_mode_t mode = U3LA_MODE_LOGIC;
    uint64_t samplerate = 20000000ULL;
    bool has_samplerate = false;
    double duration_ms = 100.0;
    bool has_duration = false;
    uint64_t explicit_samples = 0;
    bool has_samples = false;
    uint8_t channels = 16;
    double threshold_v = 0.0;
    bool has_threshold = false;
    uint64_t pretrigger_pct = 10;
    uint64_t timeout_ms = 3000;
    uint64_t adc_channel = 0;
    uint64_t adc_bits = 10;
    double adc_ratio = U3LA_WEU6_ADC_RATIO_DEFAULT;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: u3la-engine capture --output <file.sr> [options]\n"
                    "  --driver <wch-ch32h417|demo> (default: wch-ch32h417)\n"
                    "  --conn <ch375/0>\n"
                    "  --mode logic|adc (default: logic)\n"
                    "  --samplerate <hz|20M|162.5M|400k> (default: 20M logic, 10M adc)\n"
                    "  --duration-ms <ms> | --samples <n> (default: 100 ms)\n"
                    "  --channels 8|16 (default: 16)\n"
                    "  --keep-channels <D0,D1,...> (mask unselected logic channels to 0 before .sr compression)\n"
                    "  --threshold-v <1.16..3.32>\n"
                    "  --trigger <D0:rising|falling|edge|high|low>\n"
                    "  --pretrigger-pct <0..80> (default: 10)\n"
                    "  --timeout-ms <ms> (default: 3000)\n"
                    "  --adc-channel 0|1 (default: 0)\n"
                    "  --adc-bits 8|10 (default: 10)\n"
                    "  --adc-ratio <float> (default: 1.0)\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "capture");
            u3la_json_end_object(&j);
            return 0;
        } else if (strcmp(argv[i], "--driver") == 0 && i + 1 < argc) {
            driver_name = argv[++i];
        } else if (strcmp(argv[i], "--conn") == 0 && i + 1 < argc) {
            conn_spec = argv[++i];
        } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "logic") == 0) {
                mode = U3LA_MODE_LOGIC;
            } else if (strcmp(m, "adc") == 0) {
                mode = U3LA_MODE_ADC;
            } else {
                u3la_emit_error_json("INVALID_ARG", "--mode must be 'logic' or 'adc'");
                return 1;
            }
        } else if (strcmp(argv[i], "--samplerate") == 0 && i + 1 < argc) {
            if (!u3la_parse_rate_hz(argv[++i], &samplerate)) {
                u3la_emit_error_json("INVALID_ARG", "Invalid --samplerate value");
                return 1;
            }
            has_samplerate = true;
        } else if (strcmp(argv[i], "--duration-ms") == 0 && i + 1 < argc) {
            char *endp = NULL;
            duration_ms = strtod(argv[++i], &endp);
            if (!endp || *endp != '\0' || !isfinite(duration_ms) || duration_ms <= 0.0) {
                u3la_emit_error_json("INVALID_ARG", "--duration-ms must be > 0");
                return 1;
            }
            has_duration = true;
        } else if (strcmp(argv[i], "--samples") == 0 && i + 1 < argc) {
            char *endp = NULL;
            unsigned long long v = strtoull(argv[++i], &endp, 10);
            if (!endp || *endp != '\0' || v == 0) {
                u3la_emit_error_json("INVALID_ARG", "--samples must be a positive integer");
                return 1;
            }
            explicit_samples = (uint64_t)v;
            has_samples = true;
        } else if (strcmp(argv[i], "--channels") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v != 8 && v != 16) {
                u3la_emit_error_json("INVALID_ARG", "--channels must be 8 or 16");
                return 1;
            }
            channels = (uint8_t)v;
        } else if (strcmp(argv[i], "--keep-channels") == 0 && i + 1 < argc) {
            keep_channels_spec = argv[++i];
        } else if (strcmp(argv[i], "--threshold-v") == 0 && i + 1 < argc) {
            char *endp = NULL;
            threshold_v = strtod(argv[++i], &endp);
            if (!endp || *endp != '\0' || !isfinite(threshold_v) ||
                threshold_v < U3LA_WEU6_THRESHOLD_MIN_V ||
                threshold_v > U3LA_WEU6_THRESHOLD_MAX_V) {
                u3la_emit_error_json("INVALID_ARG", "--threshold-v must be within [1.16, 3.32] V");
                return 1;
            }
            has_threshold = true;
        } else if (strcmp(argv[i], "--trigger") == 0 && i + 1 < argc) {
            trigger_spec = argv[++i];
        } else if (strcmp(argv[i], "--pretrigger-pct") == 0 && i + 1 < argc) {
            char *endp = NULL;
            unsigned long long v = strtoull(argv[++i], &endp, 10);
            if (!endp || *endp != '\0' || v > 80) {
                u3la_emit_error_json("INVALID_ARG", "--pretrigger-pct must be within [0, 80]");
                return 1;
            }
            pretrigger_pct = (uint64_t)v;
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            char *endp = NULL;
            unsigned long long v = strtoull(argv[++i], &endp, 10);
            if (!endp || *endp != '\0' || v == 0) {
                u3la_emit_error_json("INVALID_ARG", "--timeout-ms must be > 0");
                return 1;
            }
            timeout_ms = (uint64_t)v;
        } else if (strcmp(argv[i], "--adc-channel") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v != 0 && v != 1) {
                u3la_emit_error_json("INVALID_ARG", "--adc-channel must be 0 or 1");
                return 1;
            }
            adc_channel = (uint64_t)v;
        } else if (strcmp(argv[i], "--adc-bits") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v != 8 && v != 10) {
                u3la_emit_error_json("INVALID_ARG", "--adc-bits must be 8 or 10");
                return 1;
            }
            adc_bits = (uint64_t)v;
        } else if (strcmp(argv[i], "--adc-ratio") == 0 && i + 1 < argc) {
            char *endp = NULL;
            adc_ratio = strtod(argv[++i], &endp);
            if (!endp || *endp != '\0' || !isfinite(adc_ratio) || adc_ratio <= 0.0) {
                u3la_emit_error_json("INVALID_ARG", "--adc-ratio must be > 0");
                return 1;
            }
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown or incomplete option for capture: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (!output_path || !output_path[0]) {
        u3la_emit_error_json("INVALID_ARG", "--output <path.sr> is required");
        return 1;
    }
    if (has_duration && has_samples) {
        u3la_emit_error_json("INVALID_ARG", "--duration-ms and --samples are mutually exclusive");
        return 1;
    }
    if (mode == U3LA_MODE_ADC && trigger_spec && trigger_spec[0]) {
        u3la_emit_error_json("INVALID_ARG", "Digital --trigger is only supported in --mode logic");
        return 1;
    }
    if (mode == U3LA_MODE_ADC && keep_channels_spec && keep_channels_spec[0]) {
        u3la_emit_error_json("INVALID_ARG", "--keep-channels is only supported in --mode logic");
        return 1;
    }
    if (mode == U3LA_MODE_ADC && !has_samplerate) {
        samplerate = U3LA_WEU6_ADC_DEFAULT_RATE_HZ;
    }

    bool has_keep_mask = false;
    uint16_t keep_mask = 0xFFFFU;
    if (mode == U3LA_MODE_LOGIC && keep_channels_spec && keep_channels_spec[0]) {
        char kerr[256] = {0};
        if (!parse_keep_channels(keep_channels_spec, channels, &keep_mask, kerr, sizeof(kerr))) {
            u3la_emit_error_json("INVALID_ARG", kerr);
            return 1;
        }
        has_keep_mask = true;
    }

    const uint64_t bytes_per_sample = (mode == U3LA_MODE_LOGIC)
        ? ((channels <= 8) ? 1ULL : 2ULL)
        : ((adc_bits <= 8) ? 1ULL : 2ULL);
    const uint64_t max_samples = U3LA_MAX_RAW_BYTES_LIMIT / bytes_per_sample;

    uint64_t limit_samples = 0;
    if (has_samples) {
        limit_samples = explicit_samples;
    } else {
        double calc = ceil((double)samplerate * duration_ms / 1000.0);
        if (calc < 1.0) calc = 1.0;
        if (calc > (double)max_samples) {
            char lmsg[256];
            snprintf(lmsg, sizeof(lmsg),
                     "Requested capture exceeds 4 GiB raw data safety limit (max %" PRIu64 " samples at %" PRIu64 " B/sample)",
                     max_samples, bytes_per_sample);
            u3la_emit_error_json("INVALID_ARG", lmsg);
            return 1;
        }
        limit_samples = (uint64_t)calc;
    }
    if (limit_samples > max_samples) {
        char lmsg[256];
        snprintf(lmsg, sizeof(lmsg),
                 "Requested capture exceeds 4 GiB raw data safety limit (max %" PRIu64 " samples at %" PRIu64 " B/sample)",
                 max_samples, bytes_per_sample);
        u3la_emit_error_json("INVALID_ARG", lmsg);
        return 1;
    }

    /* Open device via selected driver */
    struct sr_dev_driver *drv = NULL;
    struct sr_dev_inst *sdi = NULL;
    char err_code[64] = {0};
    char err_msg[256] = {0};

    if (u3la_scan_and_open(ctx, driver_name, conn_spec, &drv, &sdi,
                           err_code, sizeof(err_code),
                           err_msg, sizeof(err_msg)) != 0) {
        u3la_emit_error_json(err_code, err_msg);
        return 1;
    }

    bool is_wch = (strcmp(driver_name, U3LA_DRIVER_NAME) == 0);

    /* Create parent directory for output_path */
    char *parent_dir = g_path_get_dirname(output_path);
    if (parent_dir && parent_dir[0] && strcmp(parent_dir, ".") != 0) {
        if (g_mkdir_with_parents(parent_dir, 0755) != 0) {
            g_free(parent_dir);
            sr_dev_close(sdi);
            u3la_emit_error_json("IO_ERROR", "Failed to create parent directory for --output");
            return 1;
        }
    }
    g_free(parent_dir);

    int ret = SR_OK;

    if (is_wch) {
        /* Configure WCH device mode */
        ret = u3la_sr_config_set(sdi, NULL, SR_CONF_PATTERN_MODE,
                                 g_variant_new_string(mode == U3LA_MODE_LOGIC ? "Logic Analyzer" : "ADC"));
        if (ret != SR_OK) {
            sr_dev_close(sdi);
            u3la_emit_error_json("CONFIG_ERROR", "Failed to set device mode");
            return 1;
        }

        if (mode == U3LA_MODE_LOGIC) {
            ret = u3la_sr_config_set(sdi, NULL, SR_CONF_NUM_LOGIC_CHANNELS,
                                     g_variant_new_int32((gint32)channels));
            if (ret != SR_OK) {
                sr_dev_close(sdi);
                u3la_emit_error_json("CONFIG_ERROR", "Failed to set logic channel count");
                return 1;
            }
        } else {
            ret = u3la_sr_config_set(sdi, NULL, SR_CONF_ADC_CHANNEL,
                                     g_variant_new_uint64(adc_channel));
            if (ret != SR_OK) {
                sr_dev_close(sdi);
                u3la_emit_error_json("CONFIG_ERROR", "Failed to set ADC channel");
                return 1;
            }
            ret = u3la_sr_config_set(sdi, NULL, SR_CONF_ADC_PRECISION,
                                     g_variant_new_uint64(adc_bits));
            if (ret != SR_OK) {
                sr_dev_close(sdi);
                u3la_emit_error_json("CONFIG_ERROR", "Failed to set ADC precision");
                return 1;
            }
            ret = u3la_sr_config_set(sdi, NULL, SR_CONF_ADC_RATIO,
                                     g_variant_new_double(adc_ratio));
            if (ret != SR_OK) {
                sr_dev_close(sdi);
                u3la_emit_error_json("CONFIG_ERROR", "Failed to set ADC ratio");
                return 1;
            }
        }
    }

    /* Channel enable/disable */
    uint8_t active_logic_channels = 0;
    if (mode == U3LA_MODE_LOGIC) {
        for (GSList *l = sr_dev_inst_channels_get(sdi); l; l = l->next) {
            struct sr_channel *ch = (struct sr_channel *)l->data;
            if (!ch) continue;
            gboolean en = (ch->type == SR_CHANNEL_LOGIC && ch->index < (int)channels);
            sr_dev_channel_enable(ch, en);
            if (en && active_logic_channels < U3LA_WEU6_LOGIC_CHANNELS) {
                active_logic_channels++;
            }
        }
        if (active_logic_channels == 0) {
            active_logic_channels = channels;
        }
    } else {
        char target_aname[8];
        snprintf(target_aname, sizeof(target_aname), "A%" PRIu64, adc_channel);
        for (GSList *l = sr_dev_inst_channels_get(sdi); l; l = l->next) {
            struct sr_channel *ch = (struct sr_channel *)l->data;
            if (!ch) continue;
            gboolean en = (ch->type == SR_CHANNEL_ANALOG && ch->name &&
                           strcmp(ch->name, target_aname) == 0);
            sr_dev_channel_enable(ch, en);
        }
    }

    /* Samplerate (must be set after mode and logic channel count) */
    ret = u3la_sr_config_set(sdi, NULL, SR_CONF_SAMPLERATE, g_variant_new_uint64(samplerate));
    if (ret != SR_OK) {
        sr_dev_close(sdi);
        u3la_emit_error_json("CONFIG_ERROR", "Unsupported --samplerate for current driver/USB/mode configuration");
        return 1;
    }

    /* Threshold voltage (optional, WCH logic mode only) */
    uint16_t applied_dac = 0;
    GVariant *gv = NULL;
    if (is_wch) {
        if (mode == U3LA_MODE_LOGIC && has_threshold) {
            applied_dac = u3la_threshold_v_to_dac(threshold_v);
            ret = u3la_sr_config_set(sdi, NULL, SR_CONF_THRESHOLD_VALUE_1,
                                     g_variant_new_uint64(applied_dac));
            if (ret != SR_OK) {
                sr_dev_close(sdi);
                u3la_emit_error_json("CONFIG_ERROR", "Failed to apply threshold voltage DAC code");
                return 1;
            }
        } else if (sr_config_get(drv, sdi, NULL, SR_CONF_THRESHOLD_VALUE_1, &gv) == SR_OK && gv) {
            applied_dac = (uint16_t)g_variant_get_uint64(gv);
            g_variant_unref(gv);
            gv = NULL;
        }
    }

    /* Sample limit, capture ratio, hard timeout */
    u3la_sr_config_set(sdi, NULL, SR_CONF_LIMIT_SAMPLES, g_variant_new_uint64(limit_samples));
    u3la_sr_config_set(sdi, NULL, SR_CONF_CAPTURE_RATIO, g_variant_new_uint64(pretrigger_pct));
    if (is_wch) {
        u3la_sr_config_set(sdi, NULL, SR_CONF_LIMIT_MSEC, g_variant_new_uint64(timeout_ms));
    }

    /* Session & trigger setup */
    struct sr_session *session = NULL;
    if (sr_session_new(ctx, &session) != SR_OK) {
        sr_dev_close(sdi);
        u3la_emit_error_json("SESSION_ERROR", "Failed to create sigrok session");
        return 1;
    }

    if (sr_session_dev_add(session, sdi) != SR_OK) {
        sr_session_destroy(session);
        sr_dev_close(sdi);
        u3la_emit_error_json("SESSION_ERROR", "Failed to add device to session");
        return 1;
    }

    struct sr_trigger *trig = NULL;
    if (mode == U3LA_MODE_LOGIC && trigger_spec && trigger_spec[0]) {
        trig = build_trigger(sdi, trigger_spec, active_logic_channels, err_msg, sizeof(err_msg));
        if (!trig) {
            sr_session_destroy(session);
            sr_dev_close(sdi);
            u3la_emit_error_json("INVALID_ARG", err_msg);
            return 1;
        }
        sr_session_trigger_set(session, trig);
    }

    /* Remove stale output archive if present before creating srzip writer */
    if (g_file_test(output_path, G_FILE_TEST_EXISTS)) {
        g_remove(output_path);
    }

    /* Setup srzip output writer */
    char srzip_name[] = "srzip";
    const struct sr_output_module *omod = sr_output_find(srzip_name);
    if (!omod) {
        sr_session_destroy(session);
        sr_dev_close(sdi);
        u3la_emit_error_json("INTERNAL_ERROR", "libsigrok srzip output module not found");
        return 1;
    }
    const struct sr_output *srzip_out = sr_output_new(omod, NULL, sdi, output_path);
    if (!srzip_out) {
        sr_session_destroy(session);
        sr_dev_close(sdi);
        u3la_emit_error_json("IO_ERROR", "Failed to initialize srzip writer for --output");
        return 1;
    }

    capture_ctx_t cctx;
    memset(&cctx, 0, sizeof(cctx));
    cctx.mode = mode;
    cctx.num_logic_channels = active_logic_channels;
    cctx.samplerate = samplerate;
    cctx.srzip_out = srzip_out;
    cctx.has_keep_mask = has_keep_mask;
    cctx.keep_mask = keep_mask;

    sr_session_datafeed_callback_add(session, datafeed_cb, &cctx);

    /* QPC time anchor before start */
    int64_t qpc_freq = get_qpc_freq();
    int64_t unix_start_us = g_get_real_time();
    int64_t qpc_before_start = get_qpc_now();

    ret = sr_session_start(session);
    if (ret != SR_OK) {
        sr_output_free(srzip_out);
        sr_session_destroy(session);
        sr_dev_close(sdi);
        free(cctx.masked_buf);
        free(cctx.analog_tmp);
        u3la_emit_error_json("CAPTURE_ERROR", "sr_session_start failed");
        return 1;
    }

    sr_session_run(session);
    sr_session_stop(session);
    int64_t qpc_after_stop = get_qpc_now();

    if (mode == U3LA_MODE_LOGIC) {
        finalize_logic_stats(&cctx);
    }

    /* Query hardware overflow and USB version (WCH driver only) */
    bool hw_overflow = false;
    uint64_t usb_ver = 0;
    if (is_wch) {
        if (sr_config_get(drv, sdi, NULL, SR_CONF_OVERFLOW_OCCURRED, &gv) == SR_OK && gv) {
            hw_overflow = g_variant_get_boolean(gv) ? true : false;
            g_variant_unref(gv);
            gv = NULL;
        }
        if (sr_config_get(drv, sdi, NULL, SR_CONF_USB_VERSION, &gv) == SR_OK && gv) {
            usb_ver = g_variant_get_uint64(gv);
            g_variant_unref(gv);
            gv = NULL;
        }
    }

    sr_output_free(srzip_out);
    sr_session_destroy(session);
    sr_dev_close(sdi);
    free(cctx.masked_buf);
    free(cctx.analog_tmp);

    bool timed_out = (trigger_spec != NULL && trigger_spec[0] != '\0' && !cctx.triggered);
    bool compromised = hw_overflow || timed_out || cctx.output_error;
    char warning_buf[512] = {0};
    if (hw_overflow) {
        snprintf(warning_buf, sizeof(warning_buf),
                 "Hardware FIFO overflow occurred during capture (USB %u.0, %u ch @ %" PRIu64 " Hz). "
                 "Lower --samplerate (e.g. <= 162.5M for 16ch USB3) or switch to --channels 8.",
                 (unsigned)usb_ver, (unsigned)active_logic_channels, samplerate);
    } else if (timed_out) {
        snprintf(warning_buf, sizeof(warning_buf),
                 "Trigger '%s' did not fire within %" PRIu64 " ms timeout. "
                 "Check wiring, signal activity, or adjust --threshold-v / --timeout-ms.",
                 trigger_spec, timeout_ms);
    } else if (cctx.output_error) {
        snprintf(warning_buf, sizeof(warning_buf),
                 "Failed to write one or more packets to output .sr archive.");
    }

    /* Emit structured JSON response */
    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "driver", driver_name);
    u3la_json_kv_string(&j, "mode", mode == U3LA_MODE_LOGIC ? "logic" : "adc");
    u3la_json_kv_string(&j, "output", output_path);
    if (is_wch) {
        u3la_json_kv_uint64(&j, "usb_version", usb_ver);
    } else {
        u3la_json_kv_null(&j, "usb_version");
    }
    u3la_json_kv_uint64(&j, "samplerate_hz", samplerate);
    u3la_json_kv_uint64(&j, "requested_samples", limit_samples);
    u3la_json_kv_uint64(&j, "captured_samples",
                        mode == U3LA_MODE_LOGIC ? cctx.total_logic_samples : cctx.analog.samples);
    u3la_json_kv_bool(&j, "triggered", cctx.triggered);
    u3la_json_kv_bool(&j, "complete", cctx.ended);

    if (mode == U3LA_MODE_LOGIC) {
        u3la_json_kv_uint64(&j, "channels", active_logic_channels);
        if (has_keep_mask) {
            u3la_json_key(&j, "keep_channels");
            u3la_json_begin_array(&j);
            for (int ch = 0; ch < (int)active_logic_channels; ch++) {
                if (keep_mask & (uint16_t)(1U << ch)) {
                    char cname[8];
                    snprintf(cname, sizeof(cname), "D%d", ch);
                    u3la_json_string(&j, cname);
                }
            }
            u3la_json_end_array(&j);
        } else {
            u3la_json_kv_null(&j, "keep_channels");
        }
        if (is_wch) {
            u3la_json_kv_uint64(&j, "threshold_dac", applied_dac);
            u3la_json_kv_double(&j, "threshold_v", u3la_dac_to_threshold_v(applied_dac));
        } else {
            u3la_json_kv_null(&j, "threshold_dac");
            u3la_json_kv_null(&j, "threshold_v");
        }
    } else {
        u3la_json_kv_uint64(&j, "adc_channel", adc_channel);
        u3la_json_kv_uint64(&j, "adc_bits", adc_bits);
        u3la_json_kv_double(&j, "adc_ratio", adc_ratio);
    }

    /* QPC time anchor */
    u3la_json_key(&j, "timing");
    u3la_json_begin_object(&j);
    u3la_json_kv_int64(&j, "qpc_frequency_hz", qpc_freq);
    u3la_json_kv_int64(&j, "qpc_before_start", qpc_before_start);
    if (cctx.got_first_packet) {
        u3la_json_kv_int64(&j, "qpc_first_packet", cctx.qpc_first_packet);
    } else {
        u3la_json_kv_null(&j, "qpc_first_packet");
    }
    u3la_json_kv_int64(&j, "qpc_after_stop", qpc_after_stop);
    u3la_json_kv_int64(&j, "unix_start_us", unix_start_us);
    u3la_json_end_object(&j);

    /* Physical trust envelope */
    u3la_json_key(&j, "trust");
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "hardware_overflow", hw_overflow);
    u3la_json_kv_bool(&j, "timed_out", timed_out);
    u3la_json_kv_string(&j, "reliability", compromised ? "compromised" : "ok");
    if (compromised) {
        u3la_json_kv_string(&j, "warning", warning_buf);
    } else {
        u3la_json_kv_null(&j, "warning");
    }
    u3la_json_end_object(&j);

    /* Channel health stats */
    if (mode == U3LA_MODE_LOGIC) {
        u3la_json_key(&j, "channel_stats");
        u3la_json_begin_array(&j);
        for (int ch = 0; ch < (int)active_logic_channels; ch++) {
            const logic_ch_stat_t *st = &cctx.ch[ch];
            char cname[8];
            snprintf(cname, sizeof(cname), "D%d", ch);

            const char *activity = "active";
            if (st->edges == 0) {
                activity = (st->initialized && st->initial_level) ? "stuck_high" : "stuck_low";
            }
            double duty_pct = (cctx.total_logic_samples > 0)
                ? (100.0 * (double)st->high_samples / (double)cctx.total_logic_samples)
                : 0.0;
            double est_freq_hz = (st->edges >= 2 && cctx.total_logic_samples > 0)
                ? (((double)st->edges / 2.0) * ((double)samplerate / (double)cctx.total_logic_samples))
                : 0.0;

            u3la_json_begin_object(&j);
            u3la_json_kv_string(&j, "channel", cname);
            u3la_json_kv_uint64(&j, "initial_level", st->initialized ? st->initial_level : 0);
            u3la_json_kv_uint64(&j, "final_level", st->initialized ? st->last_level : 0);
            u3la_json_kv_uint64(&j, "edges", st->edges);
            u3la_json_kv_uint64(&j, "high_samples", st->high_samples);
            u3la_json_kv_double(&j, "duty_cycle_pct", duty_pct);
            if (st->has_complete_pulse) {
                u3la_json_kv_uint64(&j, "min_pulse_samples", st->min_pulse_samples);
                u3la_json_kv_double(&j, "min_pulse_ns",
                                    (double)st->min_pulse_samples * 1e9 / (double)samplerate);
            } else {
                u3la_json_kv_null(&j, "min_pulse_samples");
                u3la_json_kv_null(&j, "min_pulse_ns");
            }
            u3la_json_kv_double(&j, "est_freq_hz", est_freq_hz);
            u3la_json_kv_string(&j, "activity", activity);
            u3la_json_end_object(&j);
        }
        u3la_json_end_array(&j);
    } else {
        double avg_v = (cctx.analog.samples > 0)
            ? (cctx.analog.sum_v / (double)cctx.analog.samples) : 0.0;
        double rms_v = (cctx.analog.samples > 0)
            ? sqrt(cctx.analog.sum_sq_v / (double)cctx.analog.samples) : 0.0;

        u3la_json_key(&j, "analog_stats");
        u3la_json_begin_object(&j);
        u3la_json_kv_uint64(&j, "samples", cctx.analog.samples);
        u3la_json_kv_double(&j, "min_v", cctx.analog.samples > 0 ? cctx.analog.min_v : 0.0);
        u3la_json_kv_double(&j, "max_v", cctx.analog.samples > 0 ? cctx.analog.max_v : 0.0);
        u3la_json_kv_double(&j, "avg_v", avg_v);
        u3la_json_kv_double(&j, "rms_v", rms_v);
        u3la_json_end_object(&j);
    }

    u3la_json_end_object(&j);
    fflush(stdout);
    return 0;
}
