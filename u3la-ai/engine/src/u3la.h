#ifndef U3LA_H
#define U3LA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <glib.h>
#include <libsigrok/libsigrok.h>

#define U3LA_ENGINE_VERSION "0.2.0"
#define U3LA_DRIVER_NAME "wch-ch32h417"

/* WEU6 hardware physical profile constants */
#define U3LA_WEU6_LOGIC_CHANNELS            16
#define U3LA_WEU6_ANALOG_CHANNELS           2
#define U3LA_WEU6_ADC_RATIO_DEFAULT         1.0
#define U3LA_WEU6_ADC_DEFAULT_RATE_HZ       10000000ULL
#define U3LA_WEU6_THRESHOLD_MIN_V           1.16
#define U3LA_WEU6_THRESHOLD_MAX_V           3.32
#define U3LA_WEU6_DAC_MIN_CODE              33
#define U3LA_WEU6_DAC_MAX_CODE              751
#define U3LA_WEU6_DAC_INTERCEPT_V           3.4222
#define U3LA_WEU6_DAC_SLOPE_V_PER_LSB       0.003009

#define U3LA_WEU6_USB3_REC_MAX_16CH_HZ      162500000ULL
#define U3LA_WEU6_USB3_REC_MAX_8CH_HZ       200000000ULL
#define U3LA_WEU6_USB2_MAX_16CH_HZ          20000000ULL
#define U3LA_WEU6_USB2_MAX_8CH_HZ           40000000ULL

/* Safety upper bound for raw capture data size (4 GiB)
 *   - 8ch logic / 8-bit ADC  (1 B/sample): up to 4,294,967,296 samples
 *   - 16ch logic / 10-bit ADC (2 B/sample): up to 2,147,483,648 samples
 */
#define U3LA_MAX_RAW_BYTES_LIMIT            (4ULL * 1024ULL * 1024ULL * 1024ULL)

typedef enum {
    U3LA_MODE_LOGIC = 0,
    U3LA_MODE_ADC   = 1
} u3la_mode_t;

/* Pure C zero-dependency JSON writer */
#define U3LA_JSON_MAX_DEPTH 32

typedef struct {
    FILE *fp;
    int depth;
    bool is_array[U3LA_JSON_MAX_DEPTH];
    bool need_comma[U3LA_JSON_MAX_DEPTH];
    bool pretty;
} u3la_json_t;

void u3la_json_init(u3la_json_t *j, FILE *fp, bool pretty);
void u3la_json_begin_object(u3la_json_t *j);
void u3la_json_end_object(u3la_json_t *j);
void u3la_json_begin_array(u3la_json_t *j);
void u3la_json_end_array(u3la_json_t *j);
void u3la_json_key(u3la_json_t *j, const char *key);
void u3la_json_string(u3la_json_t *j, const char *val);
void u3la_json_int64(u3la_json_t *j, int64_t val);
void u3la_json_uint64(u3la_json_t *j, uint64_t val);
void u3la_json_double(u3la_json_t *j, double val);
void u3la_json_bool(u3la_json_t *j, bool val);
void u3la_json_null(u3la_json_t *j);

void u3la_json_kv_string(u3la_json_t *j, const char *key, const char *val);
void u3la_json_kv_int64(u3la_json_t *j, const char *key, int64_t val);
void u3la_json_kv_uint64(u3la_json_t *j, const char *key, uint64_t val);
void u3la_json_kv_double(u3la_json_t *j, const char *key, double val);
void u3la_json_kv_bool(u3la_json_t *j, const char *key, bool val);
void u3la_json_kv_null(u3la_json_t *j, const char *key);

/* Offline .sr archive metadata & streaming reader (sr_reader.c) */
typedef struct {
    uint64_t samplerate_hz;
    uint8_t unitsize;
    uint8_t total_probes;
    char probe_names[U3LA_WEU6_LOGIC_CHANNELS][32];
    char capturefile[64];
    uint64_t total_samples;
} u3la_sr_meta_t;

/* Callback receives a contiguous chunk of logic samples within the requested window.
 * Return 0 to continue streaming, non-zero to stop early. */
typedef int (*u3la_sr_chunk_cb)(uint64_t chunk_start_sample,
                                const uint8_t *data,
                                uint64_t num_samples,
                                uint8_t unitsize,
                                void *user_data);

int u3la_sr_read_meta(const char *path, u3la_sr_meta_t *meta,
                      char *err_msg, size_t err_msg_sz);
int u3la_sr_stream_window(const char *path, const u3la_sr_meta_t *meta,
                          uint64_t start_sample, uint64_t end_sample,
                          u3la_sr_chunk_cb cb, void *user_data,
                          char *err_msg, size_t err_msg_sz);
int u3la_sr_find_probe(const u3la_sr_meta_t *meta, const char *name);
bool u3la_sr_parse_channel_list(const u3la_sr_meta_t *meta, const char *spec,
                                uint16_t *out_mask, int *out_indices, int *out_count,
                                char *err_msg, size_t err_msg_sz);
void u3la_sr_compute_window(const u3la_sr_meta_t *meta,
                            bool has_start_ms, double start_ms,
                            bool has_end_ms, double end_ms,
                            uint64_t *out_start_sample, uint64_t *out_end_sample);

/* Common helpers */
void u3la_emit_error_json(const char *code, const char *message);
const char *u3la_get_exe_dir(void);
struct sr_dev_driver *u3la_find_driver(struct sr_context *ctx, const char *name);
int u3la_sr_config_set(const struct sr_dev_inst *sdi,
                       const struct sr_channel_group *cg,
                       uint32_t key, GVariant *data);
int u3la_scan_and_open(struct sr_context *ctx,
                       const char *driver_name,
                       const char *conn_spec,
                       struct sr_dev_driver **out_drv,
                       struct sr_dev_inst **out_sdi,
                       char *err_code, size_t err_code_sz,
                       char *err_msg, size_t err_msg_sz);
bool u3la_parse_rate_hz(const char *str, uint64_t *out_hz);
uint16_t u3la_threshold_v_to_dac(double volts);
double u3la_dac_to_threshold_v(uint16_t code);

/* Subcommands */
int u3la_cmd_info(struct sr_context *ctx, int argc, char **argv);
int u3la_cmd_capture(struct sr_context *ctx, int argc, char **argv);
int u3la_cmd_discover(int argc, char **argv);
int u3la_cmd_measure(int argc, char **argv);
int u3la_cmd_decode(int argc, char **argv);
int u3la_cmd_slice(int argc, char **argv);

#endif /* U3LA_H */
