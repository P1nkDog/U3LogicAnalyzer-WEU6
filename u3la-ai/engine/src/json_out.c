#include "u3la.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

static void json_indent(u3la_json_t *j)
{
    if (!j->pretty)
        return;
    fputc('\n', j->fp);
    for (int i = 0; i < j->depth; i++) {
        fputs("  ", j->fp);
    }
}

static void json_before_value(u3la_json_t *j)
{
    if (j->depth > 0 && j->is_array[j->depth - 1]) {
        if (j->need_comma[j->depth - 1]) {
            fputc(',', j->fp);
        }
        json_indent(j);
        j->need_comma[j->depth - 1] = true;
    }
}

static void json_write_escaped(FILE *fp, const char *s)
{
    fputc('"', fp);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            switch (c) {
            case '"':  fputs("\\\"", fp); break;
            case '\\': fputs("\\\\", fp); break;
            case '\b': fputs("\\b", fp);  break;
            case '\f': fputs("\\f", fp);  break;
            case '\n': fputs("\\n", fp);  break;
            case '\r': fputs("\\r", fp);  break;
            case '\t': fputs("\\t", fp);  break;
            default:
                if (c < 0x20) {
                    fprintf(fp, "\\u%04x", (unsigned int)c);
                } else {
                    fputc((int)c, fp);
                }
                break;
            }
        }
    }
    fputc('"', fp);
}

void u3la_json_init(u3la_json_t *j, FILE *fp, bool pretty)
{
    memset(j, 0, sizeof(*j));
    j->fp = fp;
    j->pretty = pretty;
}

void u3la_json_begin_object(u3la_json_t *j)
{
    json_before_value(j);
    fputc('{', j->fp);
    if (j->depth < U3LA_JSON_MAX_DEPTH) {
        j->is_array[j->depth] = false;
        j->need_comma[j->depth] = false;
        j->depth++;
    }
}

void u3la_json_end_object(u3la_json_t *j)
{
    bool had_items = false;
    if (j->depth > 0) {
        j->depth--;
        had_items = j->need_comma[j->depth];
    }
    if (had_items) {
        json_indent(j);
    }
    fputc('}', j->fp);
    if (j->depth == 0) {
        fputc('\n', j->fp);
    }
}

void u3la_json_begin_array(u3la_json_t *j)
{
    json_before_value(j);
    fputc('[', j->fp);
    if (j->depth < U3LA_JSON_MAX_DEPTH) {
        j->is_array[j->depth] = true;
        j->need_comma[j->depth] = false;
        j->depth++;
    }
}

void u3la_json_end_array(u3la_json_t *j)
{
    bool had_items = false;
    if (j->depth > 0) {
        j->depth--;
        had_items = j->need_comma[j->depth];
    }
    if (had_items) {
        json_indent(j);
    }
    fputc(']', j->fp);
    if (j->depth == 0) {
        fputc('\n', j->fp);
    }
}

void u3la_json_key(u3la_json_t *j, const char *key)
{
    if (j->depth > 0 && !j->is_array[j->depth - 1]) {
        if (j->need_comma[j->depth - 1]) {
            fputc(',', j->fp);
        }
        json_indent(j);
        j->need_comma[j->depth - 1] = true;
    }
    json_write_escaped(j->fp, key);
    fputs(j->pretty ? ": " : ":", j->fp);
}

void u3la_json_string(u3la_json_t *j, const char *val)
{
    json_before_value(j);
    if (!val) {
        fputs("null", j->fp);
    } else {
        json_write_escaped(j->fp, val);
    }
}

void u3la_json_int64(u3la_json_t *j, int64_t val)
{
    json_before_value(j);
    fprintf(j->fp, "%" PRId64, val);
}

void u3la_json_uint64(u3la_json_t *j, uint64_t val)
{
    json_before_value(j);
    fprintf(j->fp, "%" PRIu64, val);
}

void u3la_json_double(u3la_json_t *j, double val)
{
    json_before_value(j);
    if (!isfinite(val)) {
        fputs("null", j->fp);
    } else {
        fprintf(j->fp, "%.6f", val);
    }
}

void u3la_json_bool(u3la_json_t *j, bool val)
{
    json_before_value(j);
    fputs(val ? "true" : "false", j->fp);
}

void u3la_json_null(u3la_json_t *j)
{
    json_before_value(j);
    fputs("null", j->fp);
}

void u3la_json_kv_string(u3la_json_t *j, const char *key, const char *val)
{
    u3la_json_key(j, key);
    u3la_json_string(j, val);
}

void u3la_json_kv_int64(u3la_json_t *j, const char *key, int64_t val)
{
    u3la_json_key(j, key);
    u3la_json_int64(j, val);
}

void u3la_json_kv_uint64(u3la_json_t *j, const char *key, uint64_t val)
{
    u3la_json_key(j, key);
    u3la_json_uint64(j, val);
}

void u3la_json_kv_double(u3la_json_t *j, const char *key, double val)
{
    u3la_json_key(j, key);
    u3la_json_double(j, val);
}

void u3la_json_kv_bool(u3la_json_t *j, const char *key, bool val)
{
    u3la_json_key(j, key);
    u3la_json_bool(j, val);
}

void u3la_json_kv_null(u3la_json_t *j, const char *key)
{
    u3la_json_key(j, key);
    u3la_json_null(j);
}

void u3la_emit_error_json(const char *code, const char *message)
{
    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", false);
    u3la_json_kv_string(&j, "error", code ? code : "UNKNOWN_ERROR");
    u3la_json_kv_string(&j, "message", message ? message : "");
    u3la_json_end_object(&j);
    fflush(stdout);
}
