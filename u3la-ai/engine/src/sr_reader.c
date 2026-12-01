#include "u3la.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zip.h>

typedef struct {
    zip_uint64_t zip_index;
    uint64_t chunk_order;
    uint64_t size_bytes;
} sr_chunk_info_t;

static int cmp_chunk_info(const void *a, const void *b)
{
    const sr_chunk_info_t *ca = (const sr_chunk_info_t *)a;
    const sr_chunk_info_t *cb = (const sr_chunk_info_t *)b;
    if (ca->chunk_order < cb->chunk_order) return -1;
    if (ca->chunk_order > cb->chunk_order) return 1;
    return 0;
}

static bool parse_sr_samplerate_str(const char *raw, uint64_t *out_hz)
{
    if (!raw || !raw[0] || !out_hz)
        return false;

    /* Strip whitespace so "1 MHz", "162.5 MHz", "500 kHz" become "1MHz", "162.5MHz", "500kHz" */
    char compact[64];
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < sizeof(compact); i++) {
        if (!isspace((unsigned char)raw[i])) {
            compact[j++] = raw[i];
        }
    }
    compact[j] = '\0';
    return u3la_parse_rate_hz(compact, out_hz);
}

static int collect_logic_chunks(zip_t *za, const char *capturefile,
                                sr_chunk_info_t **out_chunks, size_t *out_count)
{
    zip_int64_t nentries = zip_get_num_entries(za, 0);
    if (nentries <= 0)
        return -1;

    size_t cap = 16;
    size_t count = 0;
    sr_chunk_info_t *chunks = (sr_chunk_info_t *)malloc(cap * sizeof(sr_chunk_info_t));
    if (!chunks)
        return -1;

    size_t prefix_len = strlen(capturefile);
    for (zip_int64_t i = 0; i < nentries; i++) {
        const char *name = zip_get_name(za, (zip_uint64_t)i, 0);
        if (!name)
            continue;

        bool match = false;
        uint64_t order = 0;
        if (strcmp(name, capturefile) == 0) {
            match = true;
            order = 0;
        } else if (strncmp(name, capturefile, prefix_len) == 0 && name[prefix_len] == '-') {
            const char *nump = name + prefix_len + 1;
            if (*nump && isdigit((unsigned char)*nump)) {
                char *endp = NULL;
                unsigned long long v = strtoull(nump, &endp, 10);
                if (endp && *endp == '\0') {
                    match = true;
                    order = (uint64_t)v;
                }
            }
        }

        if (!match)
            continue;

        struct zip_stat zs;
        if (zip_stat_index(za, (zip_uint64_t)i, 0, &zs) != 0)
            continue;

        if (count == cap) {
            cap *= 2;
            sr_chunk_info_t *nb = (sr_chunk_info_t *)realloc(chunks, cap * sizeof(sr_chunk_info_t));
            if (!nb) {
                free(chunks);
                return -1;
            }
            chunks = nb;
        }
        chunks[count].zip_index = (zip_uint64_t)i;
        chunks[count].chunk_order = order;
        chunks[count].size_bytes = zs.size;
        count++;
    }

    if (count > 1) {
        qsort(chunks, count, sizeof(sr_chunk_info_t), cmp_chunk_info);
    }

    *out_chunks = chunks;
    *out_count = count;
    return 0;
}

int u3la_sr_read_meta(const char *path, u3la_sr_meta_t *meta,
                      char *err_msg, size_t err_msg_sz)
{
    if (!path || !meta) {
        snprintf(err_msg, err_msg_sz, "Invalid arguments to u3la_sr_read_meta");
        return -1;
    }
    memset(meta, 0, sizeof(*meta));

    int zerr = 0;
    zip_t *za = zip_open(path, ZIP_RDONLY, &zerr);
    if (!za) {
        snprintf(err_msg, err_msg_sz, "Failed to open .sr archive '%s' (libzip error %d)", path, zerr);
        return -1;
    }

    struct zip_stat zs;
    if (zip_stat(za, "metadata", 0, &zs) != 0 || zs.size == 0 || zs.size > 1024 * 1024) {
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "Missing or invalid 'metadata' entry in '%s'", path);
        return -1;
    }

    zip_file_t *zf = zip_fopen_index(za, zs.index, 0);
    if (!zf) {
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "Failed to read 'metadata' entry in '%s'", path);
        return -1;
    }

    char *mbuf = (char *)malloc((size_t)zs.size + 1);
    if (!mbuf) {
        zip_fclose(zf);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "Out of memory reading metadata");
        return -1;
    }
    zip_int64_t nread = zip_fread(zf, mbuf, zs.size);
    zip_fclose(zf);
    if (nread <= 0) {
        free(mbuf);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "Failed to read metadata bytes from '%s'", path);
        return -1;
    }
    mbuf[nread] = '\0';

    GKeyFile *kf = g_key_file_new();
    GError *gerr = NULL;
    if (!g_key_file_load_from_data(kf, mbuf, (gsize)nread, G_KEY_FILE_NONE, &gerr)) {
        snprintf(err_msg, err_msg_sz, "Failed to parse metadata INI: %s",
                 gerr ? gerr->message : "unknown error");
        if (gerr) g_error_free(gerr);
        g_key_file_free(kf);
        free(mbuf);
        zip_close(za);
        return -1;
    }
    free(mbuf);

    /* Locate [device 1] or first [device *] group */
    gsize ngroups = 0;
    gchar **groups = g_key_file_get_groups(kf, &ngroups);
    char dev_group[64] = {0};
    for (gsize i = 0; i < ngroups; i++) {
        if (strncmp(groups[i], "device ", 7) == 0) {
            snprintf(dev_group, sizeof(dev_group), "%s", groups[i]);
            break;
        }
    }
    g_strfreev(groups);

    if (!dev_group[0]) {
        g_key_file_free(kf);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "No [device ...] section found in metadata");
        return -1;
    }

    /* Samplerate */
    gchar *sr_str = g_key_file_get_string(kf, dev_group, "samplerate", NULL);
    if (sr_str) {
        parse_sr_samplerate_str(sr_str, &meta->samplerate_hz);
        g_free(sr_str);
    }
    if (meta->samplerate_hz == 0) {
        meta->samplerate_hz = 1000000ULL;
    }

    /* Capturefile prefix */
    gchar *cap_str = g_key_file_get_string(kf, dev_group, "capturefile", NULL);
    if (cap_str && cap_str[0]) {
        snprintf(meta->capturefile, sizeof(meta->capturefile), "%s", cap_str);
    } else {
        snprintf(meta->capturefile, sizeof(meta->capturefile), "logic-1");
    }
    g_free(cap_str);

    /* Total probes */
    gint probes = g_key_file_get_integer(kf, dev_group, "total probes", NULL);
    if (probes <= 0) probes = 8;
    if (probes > U3LA_WEU6_LOGIC_CHANNELS) probes = U3LA_WEU6_LOGIC_CHANNELS;
    meta->total_probes = (uint8_t)probes;

    /* Unitsize */
    gint us = g_key_file_get_integer(kf, dev_group, "unitsize", NULL);
    if (us == 1 || us == 2) {
        meta->unitsize = (uint8_t)us;
    } else {
        meta->unitsize = (meta->total_probes <= 8) ? 1 : 2;
    }

    /* Probe names (probe1..probeN) */
    for (int i = 0; i < (int)meta->total_probes; i++) {
        char key[32];
        snprintf(key, sizeof(key), "probe%d", i + 1);
        gchar *pname = g_key_file_get_string(kf, dev_group, key, NULL);
        if (pname && pname[0]) {
            snprintf(meta->probe_names[i], sizeof(meta->probe_names[i]), "%s", pname);
        } else {
            snprintf(meta->probe_names[i], sizeof(meta->probe_names[i]), "D%d", i);
        }
        g_free(pname);
    }

    g_key_file_free(kf);

    /* Tally logic chunks */
    sr_chunk_info_t *chunks = NULL;
    size_t nchunks = 0;
    if (collect_logic_chunks(za, meta->capturefile, &chunks, &nchunks) != 0 || nchunks == 0) {
        free(chunks);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "No logic data chunks ('%s*') found in '%s'",
                 meta->capturefile, path);
        return -1;
    }

    uint64_t total_samples = 0;
    for (size_t i = 0; i < nchunks; i++) {
        total_samples += chunks[i].size_bytes / meta->unitsize;
    }
    free(chunks);
    zip_close(za);

    if (total_samples == 0) {
        snprintf(err_msg, err_msg_sz, "Archive '%s' contains 0 logic samples", path);
        return -1;
    }
    meta->total_samples = total_samples;
    return 0;
}

int u3la_sr_stream_window(const char *path, const u3la_sr_meta_t *meta,
                          uint64_t start_sample, uint64_t end_sample,
                          u3la_sr_chunk_cb cb, void *user_data,
                          char *err_msg, size_t err_msg_sz)
{
    if (!path || !meta || !cb || meta->unitsize == 0) {
        snprintf(err_msg, err_msg_sz, "Invalid arguments to u3la_sr_stream_window");
        return -1;
    }
    if (end_sample > meta->total_samples)
        end_sample = meta->total_samples;
    if (start_sample >= end_sample)
        return 0;

    int zerr = 0;
    zip_t *za = zip_open(path, ZIP_RDONLY, &zerr);
    if (!za) {
        snprintf(err_msg, err_msg_sz, "Failed to open .sr archive '%s' (libzip error %d)", path, zerr);
        return -1;
    }

    sr_chunk_info_t *chunks = NULL;
    size_t nchunks = 0;
    if (collect_logic_chunks(za, meta->capturefile, &chunks, &nchunks) != 0 || nchunks == 0) {
        free(chunks);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "No logic chunks found in '%s'", path);
        return -1;
    }

    const size_t block_samples = 65536;
    const size_t block_bytes = block_samples * meta->unitsize;
    uint8_t *buf = (uint8_t *)malloc(block_bytes);
    if (!buf) {
        free(chunks);
        zip_close(za);
        snprintf(err_msg, err_msg_sz, "Out of memory allocating stream buffer");
        return -1;
    }

    uint64_t cursor = 0;
    int status = 0;
    bool stop_early = false;

    for (size_t i = 0; i < nchunks && !stop_early; i++) {
        uint64_t chunk_samples = chunks[i].size_bytes / meta->unitsize;
        uint64_t chunk_end = cursor + chunk_samples;

        /* Skip chunks entirely outside [start_sample, end_sample) */
        if (chunk_end <= start_sample) {
            cursor = chunk_end;
            continue;
        }
        if (cursor >= end_sample) {
            break;
        }

        zip_file_t *zf = zip_fopen_index(za, chunks[i].zip_index, 0);
        if (!zf) {
            snprintf(err_msg, err_msg_sz, "Failed to open logic chunk #%zu in '%s'", i, path);
            status = -1;
            break;
        }

        uint64_t local_pos = cursor;
        uint64_t remaining_bytes = chunk_samples * meta->unitsize;
        while (remaining_bytes > 0 && local_pos < end_sample && !stop_early) {
            size_t to_read = (remaining_bytes > block_bytes) ? block_bytes : (size_t)remaining_bytes;
            /* Align to unitsize */
            to_read = (to_read / meta->unitsize) * meta->unitsize;
            if (to_read == 0)
                break;

            zip_int64_t got = zip_fread(zf, buf, to_read);
            if (got <= 0) {
                break;
            }
            uint64_t got_samples = (uint64_t)got / meta->unitsize;
            if (got_samples == 0)
                break;

            uint64_t blk_start = local_pos;
            uint64_t blk_end = local_pos + got_samples;

            if (blk_end > start_sample && blk_start < end_sample) {
                uint64_t slice_start = (blk_start < start_sample) ? start_sample : blk_start;
                uint64_t slice_end = (blk_end > end_sample) ? end_sample : blk_end;
                uint64_t offset_samples = slice_start - blk_start;
                uint64_t count_samples = slice_end - slice_start;

                if (cb(slice_start, buf + (offset_samples * meta->unitsize),
                       count_samples, meta->unitsize, user_data) != 0) {
                    stop_early = true;
                }
            }

            local_pos += got_samples;
            remaining_bytes -= (uint64_t)got;
        }

        zip_fclose(zf);
        cursor = chunk_end;
    }

    free(buf);
    free(chunks);
    zip_close(za);
    return status;
}

int u3la_sr_find_probe(const u3la_sr_meta_t *meta, const char *name)
{
    if (!meta || !name || !name[0])
        return -1;

    for (int i = 0; i < (int)meta->total_probes; i++) {
        if (g_ascii_strcasecmp(meta->probe_names[i], name) == 0)
            return i;
    }

    /* Fallback: parse D0..D15 */
    if ((name[0] == 'D' || name[0] == 'd') && isdigit((unsigned char)name[1])) {
        char *endp = NULL;
        long idx = strtol(name + 1, &endp, 10);
        if (endp && *endp == '\0' && idx >= 0 && idx < (long)meta->total_probes)
            return (int)idx;
    }
    return -1;
}

bool u3la_sr_parse_channel_list(const u3la_sr_meta_t *meta, const char *spec,
                                uint16_t *out_mask, int *out_indices, int *out_count,
                                char *err_msg, size_t err_msg_sz)
{
    uint16_t mask = 0;
    int count = 0;

    if (!spec || !spec[0]) {
        for (int i = 0; i < (int)meta->total_probes; i++) {
            mask |= (uint16_t)(1U << i);
            if (out_indices) out_indices[count] = i;
            count++;
        }
        if (out_mask) *out_mask = mask;
        if (out_count) *out_count = count;
        return true;
    }

    char **tokens = g_strsplit(spec, ",", -1);
    for (int i = 0; tokens && tokens[i]; i++) {
        char *tok = g_strstrip(tokens[i]);
        if (!tok[0])
            continue;
        int idx = u3la_sr_find_probe(meta, tok);
        if (idx < 0) {
            snprintf(err_msg, err_msg_sz, "Unknown channel '%s' in .sr archive", tok);
            g_strfreev(tokens);
            return false;
        }
        if (!(mask & (uint16_t)(1U << idx))) {
            mask |= (uint16_t)(1U << idx);
            if (out_indices && count < U3LA_WEU6_LOGIC_CHANNELS) {
                out_indices[count] = idx;
            }
            count++;
        }
    }
    g_strfreev(tokens);

    if (count == 0) {
        snprintf(err_msg, err_msg_sz, "Empty channel list");
        return false;
    }
    if (out_mask) *out_mask = mask;
    if (out_count) *out_count = count;
    return true;
}

void u3la_sr_compute_window(const u3la_sr_meta_t *meta,
                            bool has_start_ms, double start_ms,
                            bool has_end_ms, double end_ms,
                            uint64_t *out_start_sample, uint64_t *out_end_sample)
{
    uint64_t s = 0;
    uint64_t e = meta->total_samples;

    if (has_start_ms && start_ms > 0.0) {
        double ds = floor(start_ms * (double)meta->samplerate_hz / 1000.0);
        if (ds >= (double)meta->total_samples) {
            s = meta->total_samples;
        } else {
            s = (uint64_t)ds;
        }
    }
    if (has_end_ms) {
        if (end_ms <= 0.0) {
            e = 0;
        } else {
            double de = ceil(end_ms * (double)meta->samplerate_hz / 1000.0);
            if (de < (double)meta->total_samples) {
                e = (uint64_t)de;
            }
        }
    }
    if (e < s)
        e = s;

    *out_start_sample = s;
    *out_end_sample = e;
}
