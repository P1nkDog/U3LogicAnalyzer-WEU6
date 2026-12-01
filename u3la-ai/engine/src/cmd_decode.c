#include "u3la.h"

#include <ctype.h>
#include <glib/gstdio.h>
#include <inttypes.h>
#include <libsigrokdecode/libsigrokdecode.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t start_sample;
    uint64_t end_sample;
    int ann_class;
    char *row_id;
    char *text;
} raw_ann_t;

typedef struct {
    uint64_t start_sample;
    uint64_t end_sample;
    char type[16];     /* "write" or "read" */
    char address[16];  /* "0x50" */
    uint8_t *data;
    size_t data_len;
    size_t data_cap;
    bool *acks;
    size_t ack_len;
    size_t ack_cap;
    bool complete;
} i2c_txn_t;

typedef struct {
    char channel[8];   /* "rx" or "tx" */
    uint64_t start_sample;
    uint64_t end_sample;
    uint8_t *bytes;
    size_t len;
    size_t cap;
} uart_frame_t;

typedef struct {
    const u3la_sr_meta_t *meta;
    const struct srd_decoder *dec;
    const char *decoder_id;
    bool raw_mode;
    uint64_t offset;
    uint64_t limit;

    uint64_t total_annotations;
    raw_ann_t *anns;
    size_t ann_count;
    size_t ann_cap;

    /* I2C aggregator */
    bool in_i2c_txn;
    i2c_txn_t cur_i2c;
    i2c_txn_t *i2c_txns;
    size_t i2c_count;
    size_t i2c_cap;

    /* UART aggregator */
    uart_frame_t uart_rx;
    uart_frame_t uart_tx;
} decode_ctx_t;

static int srd_stderr_log_cb(void *cb_data, int loglevel, const char *format, va_list args)
{
    (void)cb_data;
    if (loglevel > srd_log_loglevel_get())
        return SRD_OK;
    fprintf(stderr, "[libsigrokdecode:%d] ", loglevel);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    return SRD_OK;
}

static const char *get_ann_class_id(const struct srd_decoder *dec, int ann_class)
{
    if (!dec || ann_class < 0)
        return NULL;
    char **item = (char **)g_slist_nth_data(dec->annotations, (guint)ann_class);
    return (item && item[0]) ? item[0] : NULL;
}

static void i2c_txn_push_data(i2c_txn_t *t, uint8_t b)
{
    if (t->data_len == t->data_cap) {
        size_t ncap = (t->data_cap == 0) ? 16 : t->data_cap * 2;
        uint8_t *nb = (uint8_t *)realloc(t->data, ncap);
        if (!nb) return;
        t->data = nb;
        t->data_cap = ncap;
    }
    t->data[t->data_len++] = b;
}

static void i2c_txn_push_ack(i2c_txn_t *t, bool ack)
{
    if (t->ack_len == t->ack_cap) {
        size_t ncap = (t->ack_cap == 0) ? 16 : t->ack_cap * 2;
        bool *nb = (bool *)realloc(t->acks, ncap * sizeof(bool));
        if (!nb) return;
        t->acks = nb;
        t->ack_cap = ncap;
    }
    t->acks[t->ack_len++] = ack;
}

static void i2c_flush_txn(decode_ctx_t *d, bool complete)
{
    if (!d->in_i2c_txn)
        return;
    d->cur_i2c.complete = complete;
    if (d->i2c_count == d->i2c_cap) {
        size_t ncap = (d->i2c_cap == 0) ? 16 : d->i2c_cap * 2;
        i2c_txn_t *nb = (i2c_txn_t *)realloc(d->i2c_txns, ncap * sizeof(i2c_txn_t));
        if (!nb) return;
        d->i2c_txns = nb;
        d->i2c_cap = ncap;
    }
    d->i2c_txns[d->i2c_count++] = d->cur_i2c;
    memset(&d->cur_i2c, 0, sizeof(d->cur_i2c));
    d->in_i2c_txn = false;
}

static void uart_push_byte(uart_frame_t *f, const char *ch_name,
                           uint64_t ss, uint64_t es, uint8_t b)
{
    if (f->len == 0) {
        snprintf(f->channel, sizeof(f->channel), "%s", ch_name);
        f->start_sample = ss;
    }
    f->end_sample = es;
    if (f->len == f->cap) {
        size_t ncap = (f->cap == 0) ? 64 : f->cap * 2;
        uint8_t *nb = (uint8_t *)realloc(f->bytes, ncap);
        if (!nb) return;
        f->bytes = nb;
        f->cap = ncap;
    }
    f->bytes[f->len++] = b;
}

static bool parse_trailing_hex_byte(const char *s, uint8_t *out_byte)
{
    if (!s || !s[0]) return false;
    const char *p = strrchr(s, ':');
    p = p ? (p + 1) : s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (!isxdigit((unsigned char)*p)) return false;
    char *endp = NULL;
    unsigned long v = strtoul(p, &endp, 16);
    if (endp == p || v > 0xFFUL) return false;
    *out_byte = (uint8_t)v;
    return true;
}

static void ann_callback(struct srd_proto_data *pdata, void *cb_data)
{
    decode_ctx_t *d = (decode_ctx_t *)cb_data;
    if (!d || !pdata || !pdata->data)
        return;

    const struct srd_proto_data_annotation *ann =
        (const struct srd_proto_data_annotation *)pdata->data;
    const char *text = (ann->ann_text && ann->ann_text[0]) ? ann->ann_text[0] : "";
    const char *class_id = get_ann_class_id(d->dec, ann->ann_class);

    uint64_t idx = d->total_annotations++;

    /* Lightweight transaction aggregation when not in --raw mode */
    if (!d->raw_mode && strcmp(d->decoder_id, "i2c") == 0) {
        if (class_id && (strcmp(class_id, "start") == 0 || strcmp(class_id, "repeat-start") == 0)) {
            if (d->in_i2c_txn) {
                i2c_flush_txn(d, false);
            }
            d->in_i2c_txn = true;
            memset(&d->cur_i2c, 0, sizeof(d->cur_i2c));
            d->cur_i2c.start_sample = pdata->start_sample;
            d->cur_i2c.end_sample = pdata->end_sample;
        } else if (class_id && strcmp(class_id, "stop") == 0) {
            if (d->in_i2c_txn) {
                d->cur_i2c.end_sample = pdata->end_sample;
                i2c_flush_txn(d, true);
            }
        } else if (class_id && (strcmp(class_id, "address-write") == 0 || strcmp(class_id, "address-read") == 0)) {
            if (!d->in_i2c_txn) {
                d->in_i2c_txn = true;
                memset(&d->cur_i2c, 0, sizeof(d->cur_i2c));
                d->cur_i2c.start_sample = pdata->start_sample;
            }
            snprintf(d->cur_i2c.type, sizeof(d->cur_i2c.type), "%s",
                     strcmp(class_id, "address-read") == 0 ? "read" : "write");
            uint8_t addr = 0;
            if (parse_trailing_hex_byte(text, &addr)) {
                snprintf(d->cur_i2c.address, sizeof(d->cur_i2c.address), "0x%02X", (unsigned)addr);
            }
            d->cur_i2c.end_sample = pdata->end_sample;
        } else if (class_id && (strcmp(class_id, "data-write") == 0 || strcmp(class_id, "data-read") == 0)) {
            uint8_t b = 0;
            if (d->in_i2c_txn && parse_trailing_hex_byte(text, &b)) {
                i2c_txn_push_data(&d->cur_i2c, b);
                d->cur_i2c.end_sample = pdata->end_sample;
            }
        } else if (class_id && (strcmp(class_id, "ack") == 0 || strcmp(class_id, "nack") == 0)) {
            if (d->in_i2c_txn) {
                i2c_txn_push_ack(&d->cur_i2c, strcmp(class_id, "ack") == 0);
                d->cur_i2c.end_sample = pdata->end_sample;
            }
        }
        return;
    }

    if (!d->raw_mode && strcmp(d->decoder_id, "uart") == 0) {
        if (class_id && strcmp(class_id, "rx-data") == 0) {
            uint8_t b = 0;
            if (parse_trailing_hex_byte(text, &b)) {
                uart_push_byte(&d->uart_rx, "rx", pdata->start_sample, pdata->end_sample, b);
            }
        } else if (class_id && strcmp(class_id, "tx-data") == 0) {
            uint8_t b = 0;
            if (parse_trailing_hex_byte(text, &b)) {
                uart_push_byte(&d->uart_tx, "tx", pdata->start_sample, pdata->end_sample, b);
            }
        }
        return;
    }

    /* Standard paginated raw annotations */
    if (idx < d->offset)
        return;
    if (d->ann_count >= d->limit)
        return;

    if (d->ann_count == d->ann_cap) {
        size_t ncap = (d->ann_cap == 0) ? 64 : d->ann_cap * 2;
        raw_ann_t *nb = (raw_ann_t *)realloc(d->anns, ncap * sizeof(raw_ann_t));
        if (!nb) return;
        d->anns = nb;
        d->ann_cap = ncap;
    }
    raw_ann_t *ra = &d->anns[d->ann_count++];
    ra->start_sample = pdata->start_sample;
    ra->end_sample = pdata->end_sample;
    ra->ann_class = ann->ann_class;
    ra->row_id = g_strdup(class_id ? class_id : "ann");
    ra->text = g_strdup(text);
}

static int decode_chunk_cb(uint64_t chunk_start,
                           const uint8_t *data,
                           uint64_t num_samples,
                           uint8_t unitsize,
                           void *user_data)
{
    struct srd_session *sess = (struct srd_session *)user_data;
    if (srd_session_send(sess, chunk_start, chunk_start + num_samples,
                         data, num_samples * unitsize, unitsize, 0, 0) != SRD_OK) {
        return 1;
    }
    return 0;
}

static GVariant *parse_decoder_option_value(const struct srd_decoder *dec,
                                            const char *key, const char *val_str)
{
    for (GSList *l = dec ? dec->options : NULL; l; l = l->next) {
        const struct srd_decoder_option *opt = (const struct srd_decoder_option *)l->data;
        if (opt && opt->id && strcmp(opt->id, key) == 0 && opt->def) {
            if (g_variant_is_of_type(opt->def, G_VARIANT_TYPE_INT64)) {
                return g_variant_new_int64((gint64)strtoll(val_str, NULL, 10));
            }
            if (g_variant_is_of_type(opt->def, G_VARIANT_TYPE_DOUBLE)) {
                return g_variant_new_double(strtod(val_str, NULL));
            }
            return g_variant_new_string(val_str);
        }
    }
    /* Fallback: if purely numeric integer, use int64, else string */
    char *endp = NULL;
    long long iv = strtoll(val_str, &endp, 10);
    if (endp && *endp == '\0' && val_str[0] != '\0') {
        return g_variant_new_int64((gint64)iv);
    }
    return g_variant_new_string(val_str);
}

static void emit_uart_frame(u3la_json_t *j, const uart_frame_t *f, uint64_t samplerate)
{
    char *hex_buf = (char *)malloc(f->len * 3 + 1);
    char *asc_buf = (char *)malloc(f->len + 1);
    if (!hex_buf || !asc_buf) {
        free(hex_buf);
        free(asc_buf);
        return;
    }

    size_t hp = 0;
    for (size_t i = 0; i < f->len; i++) {
        if (i > 0) hex_buf[hp++] = ' ';
        hp += (size_t)snprintf(hex_buf + hp, 4, "%02X", (unsigned)f->bytes[i]);
        uint8_t c = f->bytes[i];
        asc_buf[i] = (c >= 0x20 && c <= 0x7E) || c == '\n' || c == '\r' || c == '\t'
            ? (char)c : '.';
    }
    hex_buf[hp] = '\0';
    asc_buf[f->len] = '\0';

    u3la_json_begin_object(j);
    u3la_json_kv_string(j, "channel", f->channel);
    u3la_json_kv_double(j, "start_ms", (double)f->start_sample * 1000.0 / (double)samplerate);
    u3la_json_kv_double(j, "end_ms", (double)f->end_sample * 1000.0 / (double)samplerate);
    u3la_json_kv_uint64(j, "byte_count", (uint64_t)f->len);
    u3la_json_kv_string(j, "hex", hex_buf);
    u3la_json_kv_string(j, "ascii", asc_buf);
    u3la_json_key(j, "bytes");
    u3la_json_begin_array(j);
    for (size_t i = 0; i < f->len; i++) {
        u3la_json_uint64(j, f->bytes[i]);
    }
    u3la_json_end_array(j);
    u3la_json_end_object(j);

    free(hex_buf);
    free(asc_buf);
}

int u3la_cmd_decode(int argc, char **argv)
{
    const char *sr_path = NULL;
    const char *decoder_id = NULL;
    const char *channels_spec = NULL;
    const char *options_spec = NULL;
    bool has_start_ms = false, has_end_ms = false;
    double start_ms = 0.0, end_ms = 0.0;
    uint64_t offset = 0;
    uint64_t limit = 200;
    bool raw_mode = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: u3la-engine decode <file.sr> --decoder <id> --channels <pin=D0,...> [--options k=v,...] [--start-ms <ms>] [--end-ms <ms>] [--offset <n>] [--limit <n>] [--raw]\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "decode");
            u3la_json_end_object(&j);
            return 0;
        } else if (strcmp(argv[i], "--decoder") == 0 && i + 1 < argc) {
            decoder_id = argv[++i];
        } else if (strcmp(argv[i], "--channels") == 0 && i + 1 < argc) {
            channels_spec = argv[++i];
        } else if (strcmp(argv[i], "--options") == 0 && i + 1 < argc) {
            options_spec = argv[++i];
        } else if (strcmp(argv[i], "--start-ms") == 0 && i + 1 < argc) {
            start_ms = strtod(argv[++i], NULL);
            has_start_ms = true;
        } else if (strcmp(argv[i], "--end-ms") == 0 && i + 1 < argc) {
            end_ms = strtod(argv[++i], NULL);
            has_end_ms = true;
        } else if (strcmp(argv[i], "--offset") == 0 && i + 1 < argc) {
            offset = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--limit") == 0 && i + 1 < argc) {
            limit = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--raw") == 0) {
            raw_mode = true;
        } else if (argv[i][0] != '-' && !sr_path) {
            sr_path = argv[i];
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown or invalid option for decode: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (!sr_path || !decoder_id || !channels_spec) {
        u3la_emit_error_json("INVALID_ARG",
                             "Usage: u3la-engine decode <file.sr> --decoder <id> --channels <pin=D0,...>");
        return 1;
    }

    u3la_sr_meta_t meta;
    char err_msg[256] = {0};
    if (u3la_sr_read_meta(sr_path, &meta, err_msg, sizeof(err_msg)) != 0) {
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }

    /* Configure PYTHONHOME to bundled python-portable if not already set */
    const char *exe_dir = u3la_get_exe_dir();
    char pyhome_buf[1024];
    snprintf(pyhome_buf, sizeof(pyhome_buf), "%s/python-portable", exe_dir);
    if (!getenv("PYTHONHOME") && g_file_test(pyhome_buf, G_FILE_TEST_IS_DIR)) {
#ifdef _WIN32
        _putenv_s("PYTHONHOME", pyhome_buf);
#else
        setenv("PYTHONHOME", pyhome_buf, 0);
#endif
    }

    /* Locate decoders directory */
    char dec_dir_buf[1024];
    const char *dec_dir = getenv("SIGROKDECODE_DIR");
    if (!dec_dir || !dec_dir[0]) {
        snprintf(dec_dir_buf, sizeof(dec_dir_buf), "%s/decoders", exe_dir);
        if (g_file_test(dec_dir_buf, G_FILE_TEST_IS_DIR)) {
            dec_dir = dec_dir_buf;
        } else {
            dec_dir = NULL;
        }
    }

    srd_log_callback_set(srd_stderr_log_cb, NULL);
    srd_log_loglevel_set(SRD_LOG_WARN);

    if (srd_init(dec_dir) != SRD_OK) {
        u3la_emit_error_json("DECODE_INIT_FAILED", "Failed to initialize libsigrokdecode");
        return 1;
    }

    if (srd_decoder_load(decoder_id) != SRD_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to load protocol decoder '%s'", decoder_id);
        srd_exit();
        u3la_emit_error_json("DECODER_NOT_FOUND", msg);
        return 1;
    }

    struct srd_decoder *dec = srd_decoder_get_by_id(decoder_id);
    struct srd_session *sess = NULL;
    if (srd_session_new(&sess) != SRD_OK) {
        srd_exit();
        u3la_emit_error_json("DECODE_ERROR", "Failed to create libsigrokdecode session");
        return 1;
    }

    /* Parse --options k=v,... */
    GHashTable *opt_hash = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, (GDestroyNotify)g_variant_unref);
    if (options_spec && options_spec[0]) {
        char **toks = g_strsplit(options_spec, ",", -1);
        for (int i = 0; toks && toks[i]; i++) {
            char *t = g_strstrip(toks[i]);
            if (!t[0]) continue;
            char *eq = strchr(t, '=');
            if (!eq || eq == t || eq[1] == '\0') {
                g_strfreev(toks);
                g_hash_table_destroy(opt_hash);
                srd_session_destroy(sess);
                srd_exit();
                u3la_emit_error_json("INVALID_ARG", "Invalid --options entry (expected key=value)");
                return 1;
            }
            *eq = '\0';
            GVariant *v = parse_decoder_option_value(dec, t, eq + 1);
            g_hash_table_insert(opt_hash, g_strdup(t), g_variant_ref_sink(v));
        }
        g_strfreev(toks);
    }

    struct srd_decoder_inst *di = srd_inst_new(sess, decoder_id, opt_hash);
    g_hash_table_destroy(opt_hash);
    if (!di) {
        srd_session_destroy(sess);
        srd_exit();
        u3la_emit_error_json("DECODE_ERROR", "Failed to instantiate protocol decoder (check --options)");
        return 1;
    }

    /* Parse --channels pin=D0,... (libsigrokdecode expects GVariant int32 values) */
    GHashTable *ch_hash = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, (GDestroyNotify)g_variant_unref);
    char **ctoks = g_strsplit(channels_spec, ",", -1);
    for (int i = 0; ctoks && ctoks[i]; i++) {
        char *t = g_strstrip(ctoks[i]);
        if (!t[0]) continue;
        char *eq = strchr(t, '=');
        if (!eq || eq == t || eq[1] == '\0') {
            g_strfreev(ctoks);
            g_hash_table_destroy(ch_hash);
            srd_session_destroy(sess);
            srd_exit();
            u3la_emit_error_json("INVALID_ARG", "Invalid --channels mapping (expected pin=D0)");
            return 1;
        }
        *eq = '\0';
        int probe_idx = u3la_sr_find_probe(&meta, eq + 1);
        if (probe_idx < 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown probe '%s' in --channels", eq + 1);
            g_strfreev(ctoks);
            g_hash_table_destroy(ch_hash);
            srd_session_destroy(sess);
            srd_exit();
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
        g_hash_table_insert(ch_hash, g_strdup(t),
                            g_variant_ref_sink(g_variant_new_int32(probe_idx)));
    }
    g_strfreev(ctoks);

    if (srd_inst_channel_set_all(di, ch_hash) != SRD_OK) {
        g_hash_table_destroy(ch_hash);
        srd_session_destroy(sess);
        srd_exit();
        u3la_emit_error_json("INVALID_ARG", "Failed to bind decoder channels (check pin names)");
        return 1;
    }
    g_hash_table_destroy(ch_hash);

    decode_ctx_t dctx;
    memset(&dctx, 0, sizeof(dctx));
    dctx.meta = &meta;
    dctx.dec = dec;
    dctx.decoder_id = decoder_id;
    dctx.raw_mode = raw_mode;
    dctx.offset = offset;
    dctx.limit = limit;

    srd_pd_output_callback_add(sess, SRD_OUTPUT_ANN, ann_callback, &dctx);

    /* Must be set after srd_inst_new() so decoder instances receive metadata() */
    srd_session_metadata_set(sess, SRD_CONF_SAMPLERATE, g_variant_new_uint64(meta.samplerate_hz));

    if (srd_session_start(sess) != SRD_OK) {
        srd_session_destroy(sess);
        srd_exit();
        u3la_emit_error_json("DECODE_ERROR", "srd_session_start failed");
        return 1;
    }

    uint64_t win_start = 0, win_end = meta.total_samples;
    u3la_sr_compute_window(&meta, has_start_ms, start_ms, has_end_ms, end_ms, &win_start, &win_end);

    if (u3la_sr_stream_window(sr_path, &meta, win_start, win_end,
                              decode_chunk_cb, sess, err_msg, sizeof(err_msg)) != 0) {
        srd_session_terminate_reset(sess);
        srd_session_destroy(sess);
        srd_exit();
        u3la_emit_error_json("DECODE_ERROR", err_msg);
        return 1;
    }

    srd_session_send_eof(sess);
    srd_session_terminate_reset(sess);
    srd_session_destroy(sess);
    srd_exit();

    if (dctx.in_i2c_txn) {
        i2c_flush_txn(&dctx, false);
    }

    /* Emit JSON */
    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "file", sr_path);
    u3la_json_kv_string(&j, "decoder", decoder_id);
    u3la_json_kv_uint64(&j, "samplerate_hz", meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_start_ms", (double)win_start * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_end_ms", (double)win_end * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_uint64(&j, "total_annotations", dctx.total_annotations);

    if (!raw_mode && strcmp(decoder_id, "i2c") == 0) {
        size_t total = dctx.i2c_count;
        size_t start_i = (offset < (uint64_t)total) ? (size_t)offset : total;
        size_t end_i = start_i + (size_t)limit;
        if (end_i > total) end_i = total;
        bool trunc = (end_i < total);

        u3la_json_kv_string(&j, "aggregation", "i2c_transactions");
        u3la_json_kv_uint64(&j, "returned", (uint64_t)(end_i - start_i));
        u3la_json_kv_bool(&j, "truncated", trunc);

        u3la_json_key(&j, "transactions");
        u3la_json_begin_array(&j);
        for (size_t i = start_i; i < end_i; i++) {
            const i2c_txn_t *t = &dctx.i2c_txns[i];
            u3la_json_begin_object(&j);
            u3la_json_kv_uint64(&j, "start_sample", t->start_sample);
            u3la_json_kv_uint64(&j, "end_sample", t->end_sample);
            u3la_json_kv_double(&j, "start_ms", (double)t->start_sample * 1000.0 / (double)meta.samplerate_hz);
            u3la_json_kv_double(&j, "end_ms", (double)t->end_sample * 1000.0 / (double)meta.samplerate_hz);
            u3la_json_kv_string(&j, "type", t->type[0] ? t->type : "unknown");
            u3la_json_kv_string(&j, "address", t->address[0] ? t->address : "unknown");
            u3la_json_key(&j, "data");
            u3la_json_begin_array(&j);
            for (size_t k = 0; k < t->data_len; k++) {
                char hb[8];
                snprintf(hb, sizeof(hb), "0x%02X", (unsigned)t->data[k]);
                u3la_json_string(&j, hb);
            }
            u3la_json_end_array(&j);
            u3la_json_key(&j, "acks");
            u3la_json_begin_array(&j);
            for (size_t k = 0; k < t->ack_len; k++) {
                u3la_json_bool(&j, t->acks[k]);
            }
            u3la_json_end_array(&j);
            u3la_json_kv_bool(&j, "complete", t->complete);
            u3la_json_end_object(&j);
        }
        u3la_json_end_array(&j);
    } else if (!raw_mode && strcmp(decoder_id, "uart") == 0) {
        size_t nframes = (dctx.uart_rx.len > 0 ? 1 : 0) + (dctx.uart_tx.len > 0 ? 1 : 0);
        u3la_json_kv_string(&j, "aggregation", "uart_frames");
        u3la_json_kv_uint64(&j, "returned", (uint64_t)nframes);
        u3la_json_kv_bool(&j, "truncated", false);

        u3la_json_key(&j, "frames");
        u3la_json_begin_array(&j);
        if (dctx.uart_rx.len > 0) emit_uart_frame(&j, &dctx.uart_rx, meta.samplerate_hz);
        if (dctx.uart_tx.len > 0) emit_uart_frame(&j, &dctx.uart_tx, meta.samplerate_hz);
        u3la_json_end_array(&j);
    } else {
        bool trunc = (offset + (uint64_t)dctx.ann_count < dctx.total_annotations);
        u3la_json_kv_string(&j, "aggregation", "raw");
        u3la_json_kv_uint64(&j, "returned", (uint64_t)dctx.ann_count);
        u3la_json_kv_bool(&j, "truncated", trunc);

        u3la_json_key(&j, "annotations");
        u3la_json_begin_array(&j);
        for (size_t i = 0; i < dctx.ann_count; i++) {
            const raw_ann_t *a = &dctx.anns[i];
            u3la_json_begin_object(&j);
            u3la_json_kv_uint64(&j, "start_sample", a->start_sample);
            u3la_json_kv_uint64(&j, "end_sample", a->end_sample);
            u3la_json_kv_double(&j, "start_ms", (double)a->start_sample * 1000.0 / (double)meta.samplerate_hz);
            u3la_json_kv_double(&j, "end_ms", (double)a->end_sample * 1000.0 / (double)meta.samplerate_hz);
            u3la_json_kv_string(&j, "row", a->row_id);
            u3la_json_kv_string(&j, "text", a->text);
            u3la_json_end_object(&j);
        }
        u3la_json_end_array(&j);
    }

    u3la_json_end_object(&j);
    fflush(stdout);

    /* Free allocated buffers */
    for (size_t i = 0; i < dctx.ann_count; i++) {
        g_free(dctx.anns[i].row_id);
        g_free(dctx.anns[i].text);
    }
    free(dctx.anns);
    for (size_t i = 0; i < dctx.i2c_count; i++) {
        free(dctx.i2c_txns[i].data);
        free(dctx.i2c_txns[i].acks);
    }
    free(dctx.i2c_txns);
    free(dctx.uart_rx.bytes);
    free(dctx.uart_tx.bytes);

    return 0;
}
