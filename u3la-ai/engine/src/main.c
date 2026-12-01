#include "u3la.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

static char g_exe_dir[1024] = {0};

static void init_exe_dir(const char *argv0)
{
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, g_exe_dir, (DWORD)sizeof(g_exe_dir) - 1);
    if (n > 0 && n < sizeof(g_exe_dir)) {
        g_exe_dir[n] = '\0';
        char *slash = strrchr(g_exe_dir, '\\');
        char *fslash = strrchr(g_exe_dir, '/');
        char *last = (slash > fslash) ? slash : fslash;
        if (last) *last = '\0';
        return;
    }
#endif
    if (argv0) {
        snprintf(g_exe_dir, sizeof(g_exe_dir), "%s", argv0);
        char *slash = strrchr(g_exe_dir, '\\');
        char *fslash = strrchr(g_exe_dir, '/');
        char *last = (slash > fslash) ? slash : fslash;
        if (last) {
            *last = '\0';
            return;
        }
    }
    snprintf(g_exe_dir, sizeof(g_exe_dir), ".");
}

const char *u3la_get_exe_dir(void)
{
    return g_exe_dir[0] ? g_exe_dir : ".";
}

static int sr_stderr_log_cb(void *cb_data, int loglevel, const char *format, va_list args)
{
    (void)cb_data;
    if (loglevel > sr_log_loglevel_get())
        return SR_OK;
    fprintf(stderr, "[libsigrok:%d] ", loglevel);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    return SR_OK;
}

struct sr_dev_driver *u3la_find_driver(struct sr_context *ctx, const char *name)
{
    struct sr_dev_driver **drivers = sr_driver_list(ctx);
    if (!drivers)
        return NULL;
    for (int i = 0; drivers[i]; i++) {
        if (drivers[i]->name && strcmp(drivers[i]->name, name) == 0) {
            return drivers[i];
        }
    }
    return NULL;
}

int u3la_sr_config_set(const struct sr_dev_inst *sdi,
                       const struct sr_channel_group *cg,
                       uint32_t key, GVariant *data)
{
    if (!data)
        return SR_ERR_ARG;
    g_variant_ref_sink(data);
    int ret = sr_config_set(sdi, cg, key, data);
    g_variant_unref(data);
    return ret;
}

int u3la_scan_and_open(struct sr_context *ctx,
                       const char *driver_name,
                       const char *conn_spec,
                       struct sr_dev_driver **out_drv,
                       struct sr_dev_inst **out_sdi,
                       char *err_code, size_t err_code_sz,
                       char *err_msg, size_t err_msg_sz)
{
    const char *target_drv = (driver_name && driver_name[0]) ? driver_name : U3LA_DRIVER_NAME;
    struct sr_dev_driver *drv = u3la_find_driver(ctx, target_drv);
    if (!drv) {
        snprintf(err_code, err_code_sz, "DRIVER_NOT_FOUND");
        snprintf(err_msg, err_msg_sz, "libsigrok driver '%s' is not registered", target_drv);
        return -1;
    }

    if (sr_driver_init(ctx, drv) != SR_OK) {
        snprintf(err_code, err_code_sz, "DRIVER_INIT_FAILED");
        snprintf(err_msg, err_msg_sz, "Failed to initialize driver '%s'", target_drv);
        return -1;
    }

    GSList *scan_opts = NULL;
    struct sr_config *conn_cfg = NULL;
    if (conn_spec && conn_spec[0]) {
        conn_cfg = g_malloc0(sizeof(*conn_cfg));
        conn_cfg->key = SR_CONF_CONN;
        conn_cfg->data = g_variant_ref_sink(g_variant_new_string(conn_spec));
        scan_opts = g_slist_append(scan_opts, conn_cfg);
    }

    GSList *devices = sr_driver_scan(drv, scan_opts);

    if (conn_cfg) {
        g_variant_unref(conn_cfg->data);
        g_free(conn_cfg);
        g_slist_free(scan_opts);
    }

    if (!devices) {
        snprintf(err_code, err_code_sz, "NO_DEVICE");
        if (conn_spec && conn_spec[0]) {
            snprintf(err_msg, err_msg_sz, "No device found for driver '%s' matching --conn '%s'",
                     target_drv, conn_spec);
        } else {
            snprintf(err_msg, err_msg_sz, "No device detected for driver '%s'", target_drv);
        }
        return -1;
    }

    struct sr_dev_inst *sdi = (struct sr_dev_inst *)devices->data;
    g_slist_free(devices);

    if (sr_dev_open(sdi) != SR_OK) {
        snprintf(err_code, err_code_sz, "OPEN_FAILED");
        snprintf(err_msg, err_msg_sz, "Failed to open device for driver '%s' (%s)",
                 target_drv,
                 sr_dev_inst_connid_get(sdi) ? sr_dev_inst_connid_get(sdi) : "unknown");
        return -1;
    }

    *out_drv = drv;
    *out_sdi = sdi;
    return 0;
}

bool u3la_parse_rate_hz(const char *str, uint64_t *out_hz)
{
    if (!str || !str[0] || !out_hz)
        return false;

    char *endp = NULL;
    double val = strtod(str, &endp);
    if (!endp || endp == str || !isfinite(val) || val <= 0.0)
        return false;

    double mult = 1.0;
    if (*endp != '\0') {
        char suffix = (char)tolower((unsigned char)*endp);
        const char *rest = endp + 1;
        if (suffix == 'k') {
            mult = 1e3;
        } else if (suffix == 'm') {
            mult = 1e6;
        } else if (suffix == 'g') {
            mult = 1e9;
        } else if (g_ascii_strcasecmp(endp, "hz") == 0) {
            mult = 1.0;
            rest = "";
        } else {
            return false;
        }
        if (*rest != '\0' && g_ascii_strcasecmp(rest, "hz") != 0)
            return false;
    }

    double hz = llround(val * mult);
    if (hz <= 0.0 || hz > 1e12)
        return false;

    *out_hz = (uint64_t)hz;
    return true;
}

uint16_t u3la_threshold_v_to_dac(double volts)
{
    double raw = (U3LA_WEU6_DAC_INTERCEPT_V - volts) / U3LA_WEU6_DAC_SLOPE_V_PER_LSB;
    long code = lround(raw);
    if (code < U3LA_WEU6_DAC_MIN_CODE)
        code = U3LA_WEU6_DAC_MIN_CODE;
    if (code > U3LA_WEU6_DAC_MAX_CODE)
        code = U3LA_WEU6_DAC_MAX_CODE;
    return (uint16_t)code;
}

double u3la_dac_to_threshold_v(uint16_t code)
{
    return U3LA_WEU6_DAC_INTERCEPT_V - ((double)code * U3LA_WEU6_DAC_SLOPE_V_PER_LSB);
}

static void print_help_stderr(void)
{
    fprintf(stderr,
            "u3la-engine %s - Headless C11 engine for CH32H417WEU6 USB 3.0 Logic Analyzer\n"
            "\n"
            "Usage:\n"
            "  u3la-engine [--verbose] <command> [options]\n"
            "\n"
            "Commands:\n"
            "  info       Inspect connected device, USB version, samplerates, and WEU6 profile\n"
            "  capture    Capture logic or ADC waveform to .sr with QPC timestamps and health stats\n"
            "  discover   Offline 16-channel blind profiling and I2C/SPI/UART candidate scoring\n"
            "  measure    Offline pulse/period/frequency and inter-channel delay measurements\n"
            "  decode     Offline protocol decoding via libsigrokdecode with transaction aggregation\n"
            "  slice      Export compressed edge-transition stream for a time window\n"
            "\n"
            "Global options:\n"
            "  -h, --help      Show usage and emit JSON descriptor\n"
            "  -V, --version   Show version in JSON\n"
            "  -v, --verbose   Enable debug logs on stderr\n",
            U3LA_ENGINE_VERSION);
}

int main(int argc, char **argv)
{
    init_exe_dir(argc > 0 ? argv[0] : NULL);

    int argi = 1;
    bool verbose = false;

    while (argi < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "--verbose") == 0 || strcmp(argv[argi], "-v") == 0) {
            verbose = true;
            argi++;
        } else if (strcmp(argv[argi], "--help") == 0 || strcmp(argv[argi], "-h") == 0) {
            print_help_stderr();
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "engine", "u3la-engine");
            u3la_json_kv_string(&j, "version", U3LA_ENGINE_VERSION);
            u3la_json_key(&j, "commands");
            u3la_json_begin_array(&j);
            u3la_json_string(&j, "info");
            u3la_json_string(&j, "capture");
            u3la_json_string(&j, "discover");
            u3la_json_string(&j, "measure");
            u3la_json_string(&j, "decode");
            u3la_json_string(&j, "slice");
            u3la_json_end_array(&j);
            u3la_json_end_object(&j);
            fflush(stdout);
            return 0;
        } else if (strcmp(argv[argi], "--version") == 0 || strcmp(argv[argi], "-V") == 0) {
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "engine", "u3la-engine");
            u3la_json_kv_string(&j, "version", U3LA_ENGINE_VERSION);
            u3la_json_kv_string(&j, "libsigrok_version", sr_package_version_string_get());
            u3la_json_end_object(&j);
            fflush(stdout);
            return 0;
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown global option: %s", argv[argi]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

    if (argi >= argc) {
        print_help_stderr();
        u3la_emit_error_json("MISSING_COMMAND",
                             "Subcommand required: info | capture | discover | measure | decode | slice");
        return 1;
    }

    const char *cmd = argv[argi++];
    int sub_argc = argc - argi;
    char **sub_argv = &argv[argi];

    /* Offline commands do not need libsigrok hardware driver initialization */
    if (strcmp(cmd, "discover") == 0) {
        return u3la_cmd_discover(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "measure") == 0) {
        return u3la_cmd_measure(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "decode") == 0) {
        return u3la_cmd_decode(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "slice") == 0) {
        return u3la_cmd_slice(sub_argc, sub_argv);
    }

    sr_log_callback_set(sr_stderr_log_cb, NULL);
    sr_log_loglevel_set(verbose ? SR_LOG_DBG : SR_LOG_WARN);

    struct sr_context *ctx = NULL;
    if (sr_init(&ctx) != SR_OK) {
        u3la_emit_error_json("SR_INIT_FAILED", "Failed to initialize libsigrok context");
        return 1;
    }

    int rc = 1;
    if (strcmp(cmd, "info") == 0) {
        rc = u3la_cmd_info(ctx, sub_argc, sub_argv);
    } else if (strcmp(cmd, "capture") == 0) {
        rc = u3la_cmd_capture(ctx, sub_argc, sub_argv);
    } else {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "Unknown command '%s' (expected: info | capture | discover | measure | decode | slice)",
                 cmd);
        u3la_emit_error_json("UNKNOWN_COMMAND", msg);
        rc = 1;
    }

    sr_exit(ctx);
    return rc;
}
