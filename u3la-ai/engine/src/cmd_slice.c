#include "u3la.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t sample;
    uint16_t mask;
    uint16_t changed_mask;
} slice_ev_t;

typedef struct {
    uint16_t sel_mask;
    uint64_t max_events;
    bool started;
    uint16_t initial_word;
    uint16_t prev_word;
    bool truncated;

    slice_ev_t *events;
    size_t count;
    size_t cap;
} slice_ctx_t;

static int slice_chunk_cb(uint64_t chunk_start,
                          const uint8_t *data,
                          uint64_t num_samples,
                          uint8_t unitsize,
                          void *user_data)
{
    slice_ctx_t *sc = (slice_ctx_t *)user_data;

    for (uint64_t s = 0; s < num_samples; s++) {
        uint16_t word = data[s * unitsize];
        if (unitsize >= 2) {
            word |= (uint16_t)((uint16_t)data[s * unitsize + 1] << 8);
        }
        word &= sc->sel_mask;

        if (!sc->started) {
            sc->initial_word = word;
            sc->prev_word = word;
            sc->started = true;
            continue;
        }

        uint16_t diff = (uint16_t)(word ^ sc->prev_word);
        if (diff == 0)
            continue;

        if ((uint64_t)sc->count >= sc->max_events) {
            sc->truncated = true;
            return 1; /* stop streaming early */
        }

        if (sc->count == sc->cap) {
            size_t ncap = (sc->cap == 0) ? 128 : sc->cap * 2;
            slice_ev_t *nb = (slice_ev_t *)realloc(sc->events, ncap * sizeof(slice_ev_t));
            if (!nb) {
                sc->truncated = true;
                return 1;
            }
            sc->events = nb;
            sc->cap = ncap;
        }
        sc->events[sc->count].sample = chunk_start + s;
        sc->events[sc->count].mask = word;
        sc->events[sc->count].changed_mask = diff;
        sc->count++;
        sc->prev_word = word;
    }

    return 0;
}

int u3la_cmd_slice(int argc, char **argv)
{
    const char *sr_path = NULL;
    const char *ch_spec = NULL;
    bool has_start_ms = false, has_end_ms = false;
    double start_ms = 0.0, end_ms = 0.0;
    uint64_t max_events = 2000;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: u3la-engine slice <file.sr> --start-ms <ms> --end-ms <ms> [--channels D0,D1,...] [--max-events <n>]\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "slice");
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
        } else if (strcmp(argv[i], "--max-events") == 0 && i + 1 < argc) {
            max_events = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (argv[i][0] != '-' && !sr_path) {
            sr_path = argv[i];
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown or invalid option for slice: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (!sr_path || !has_start_ms || !has_end_ms) {
        u3la_emit_error_json("INVALID_ARG",
                             "Usage: u3la-engine slice <file.sr> --start-ms <ms> --end-ms <ms> [--channels ...] [--max-events <n>]");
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

    uint64_t win_start = 0, win_end = meta.total_samples;
    u3la_sr_compute_window(&meta, true, start_ms, true, end_ms, &win_start, &win_end);

    slice_ctx_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.sel_mask = sel_mask;
    sc.max_events = max_events;

    if (u3la_sr_stream_window(sr_path, &meta, win_start, win_end,
                              slice_chunk_cb, &sc, err_msg, sizeof(err_msg)) != 0) {
        free(sc.events);
        u3la_emit_error_json("INVALID_SR_FILE", err_msg);
        return 1;
    }

    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "file", sr_path);
    u3la_json_kv_uint64(&j, "samplerate_hz", meta.samplerate_hz);
    u3la_json_kv_uint64(&j, "window_start_sample", win_start);
    u3la_json_kv_uint64(&j, "window_end_sample", win_end);
    u3la_json_kv_double(&j, "window_start_ms", (double)win_start * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_double(&j, "window_end_ms", (double)win_end * 1000.0 / (double)meta.samplerate_hz);
    u3la_json_kv_uint64(&j, "channel_mask", sel_mask);

    u3la_json_key(&j, "initial_levels");
    u3la_json_begin_object(&j);
    for (int i = 0; i < sel_count; i++) {
        int ch = sel_indices[i];
        u3la_json_kv_uint64(&j, meta.probe_names[ch],
                            sc.started ? ((sc.initial_word >> ch) & 1U) : 0U);
    }
    u3la_json_end_object(&j);

    u3la_json_kv_uint64(&j, "returned_events", (uint64_t)sc.count);
    u3la_json_kv_bool(&j, "truncated", sc.truncated);

    u3la_json_key(&j, "events");
    u3la_json_begin_array(&j);
    for (size_t i = 0; i < sc.count; i++) {
        u3la_json_begin_object(&j);
        u3la_json_kv_uint64(&j, "sample", sc.events[i].sample);
        u3la_json_kv_double(&j, "time_ms",
                            (double)sc.events[i].sample * 1000.0 / (double)meta.samplerate_hz);
        u3la_json_kv_uint64(&j, "mask", sc.events[i].mask);
        u3la_json_kv_uint64(&j, "changed_mask", sc.events[i].changed_mask);
        u3la_json_end_object(&j);
    }
    u3la_json_end_array(&j);

    u3la_json_end_object(&j);
    fflush(stdout);
    free(sc.events);
    return 0;
}
