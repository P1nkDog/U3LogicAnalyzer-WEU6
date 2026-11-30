#include "u3la.h"

#include <string.h>

static void emit_samplerates_array(u3la_json_t *j,
                                   const struct sr_dev_driver *drv,
                                   const struct sr_dev_inst *sdi)
{
    GVariant *gvar = NULL;
    u3la_json_begin_array(j);
    if (sr_config_list(drv, sdi, NULL, SR_CONF_SAMPLERATE, &gvar) == SR_OK && gvar) {
        GVariant *rates_v = g_variant_lookup_value(gvar, "samplerates", G_VARIANT_TYPE("at"));
        if (rates_v) {
            gsize count = 0;
            const uint64_t *rates = g_variant_get_fixed_array(rates_v, &count, sizeof(uint64_t));
            for (gsize i = 0; i < count; i++) {
                u3la_json_uint64(j, rates[i]);
            }
            g_variant_unref(rates_v);
        } else {
            GVariant *steps_v = g_variant_lookup_value(gvar, "samplerate-steps", G_VARIANT_TYPE("at"));
            if (steps_v) {
                gsize count = 0;
                const uint64_t *steps = g_variant_get_fixed_array(steps_v, &count, sizeof(uint64_t));
                for (gsize i = 0; i < count; i++) {
                    u3la_json_uint64(j, steps[i]);
                }
                g_variant_unref(steps_v);
            }
        }
        g_variant_unref(gvar);
    }
    u3la_json_end_array(j);
}

int u3la_cmd_info(struct sr_context *ctx, int argc, char **argv)
{
    const char *driver_name = U3LA_DRIVER_NAME;
    const char *conn_spec = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--driver") == 0) {
            if (i + 1 >= argc) {
                u3la_emit_error_json("INVALID_ARG", "Missing value for --driver");
                return 1;
            }
            driver_name = argv[++i];
        } else if (strcmp(argv[i], "--conn") == 0) {
            if (i + 1 >= argc) {
                u3la_emit_error_json("INVALID_ARG", "Missing value for --conn");
                return 1;
            }
            conn_spec = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "Usage: u3la-engine info [--driver wch-ch32h417|demo] [--conn ch375/0]\n");
            u3la_json_t j;
            u3la_json_init(&j, stdout, true);
            u3la_json_begin_object(&j);
            u3la_json_kv_bool(&j, "ok", true);
            u3la_json_kv_string(&j, "command", "info");
            u3la_json_kv_string(&j, "usage", "u3la-engine info [--driver wch-ch32h417|demo] [--conn ch375/0]");
            u3la_json_end_object(&j);
            return 0;
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Unknown option for info: %s", argv[i]);
            u3la_emit_error_json("INVALID_ARG", msg);
            return 1;
        }
    }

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
    uint64_t usb_ver = 0;
    uint64_t hw_ver = 0;
    uint64_t cur_dac = 0;
    GVariant *gvar = NULL;

    if (is_wch) {
        if (sr_config_get(drv, sdi, NULL, SR_CONF_USB_VERSION, &gvar) == SR_OK && gvar) {
            usb_ver = g_variant_get_uint64(gvar);
            g_variant_unref(gvar);
            gvar = NULL;
        }
        if (sr_config_get(drv, sdi, NULL, SR_CONF_HARDWARE_VERSION, &gvar) == SR_OK && gvar) {
            hw_ver = g_variant_get_uint64(gvar);
            g_variant_unref(gvar);
            gvar = NULL;
        }
        if (sr_config_get(drv, sdi, NULL, SR_CONF_THRESHOLD_VALUE_1, &gvar) == SR_OK && gvar) {
            cur_dac = g_variant_get_uint64(gvar);
            g_variant_unref(gvar);
            gvar = NULL;
        }
    }

    u3la_json_t j;
    u3la_json_init(&j, stdout, true);
    u3la_json_begin_object(&j);
    u3la_json_kv_bool(&j, "ok", true);
    u3la_json_kv_string(&j, "engine_version", U3LA_ENGINE_VERSION);

    u3la_json_key(&j, "device");
    u3la_json_begin_object(&j);
    u3la_json_kv_string(&j, "driver", driver_name);
    u3la_json_kv_string(&j, "vendor", sr_dev_inst_vendor_get(sdi));
    u3la_json_kv_string(&j, "model", sr_dev_inst_model_get(sdi));
    u3la_json_kv_string(&j, "connection_id", sr_dev_inst_connid_get(sdi));
    if (is_wch) {
        u3la_json_kv_uint64(&j, "usb_version", usb_ver);
        u3la_json_kv_uint64(&j, "hardware_version", hw_ver);
        u3la_json_kv_uint64(&j, "current_threshold_dac", cur_dac);
        u3la_json_kv_double(&j, "current_threshold_v", u3la_dac_to_threshold_v((uint16_t)cur_dac));
    } else {
        u3la_json_kv_null(&j, "usb_version");
        u3la_json_kv_null(&j, "hardware_version");
        u3la_json_kv_null(&j, "current_threshold_dac");
        u3la_json_kv_null(&j, "current_threshold_v");
    }
    u3la_json_end_object(&j);

    if (is_wch) {
        /* Ensure Logic Analyzer mode to query logic samplerates */
        u3la_sr_config_set(sdi, NULL, SR_CONF_PATTERN_MODE, g_variant_new_string("Logic Analyzer"));

        u3la_json_key(&j, "logic_samplerates_hz");
        emit_samplerates_array(&j, drv, sdi);

        /* Switch to ADC mode to query ADC samplerates, then restore */
        u3la_sr_config_set(sdi, NULL, SR_CONF_PATTERN_MODE, g_variant_new_string("ADC"));

        u3la_json_key(&j, "adc_samplerates_hz");
        emit_samplerates_array(&j, drv, sdi);

        u3la_sr_config_set(sdi, NULL, SR_CONF_PATTERN_MODE, g_variant_new_string("Logic Analyzer"));
    } else {
        u3la_json_key(&j, "logic_samplerates_hz");
        emit_samplerates_array(&j, drv, sdi);

        u3la_json_key(&j, "adc_samplerates_hz");
        u3la_json_begin_array(&j);
        u3la_json_end_array(&j);
    }

    /* Embedded WEU6 hardware physical profile */
    u3la_json_key(&j, "hardware_profile");
    u3la_json_begin_object(&j);
    u3la_json_kv_string(&j, "board", "CH32H417WEU6");
    u3la_json_kv_uint64(&j, "logic_channels", U3LA_WEU6_LOGIC_CHANNELS);
    u3la_json_kv_uint64(&j, "analog_channels", U3LA_WEU6_ANALOG_CHANNELS);
    u3la_json_kv_bool(&j, "analog_single_channel_mux", true);
    u3la_json_kv_double(&j, "adc_ratio_default", U3LA_WEU6_ADC_RATIO_DEFAULT);

    u3la_json_key(&j, "threshold_v_range");
    u3la_json_begin_array(&j);
    u3la_json_double(&j, U3LA_WEU6_THRESHOLD_MIN_V);
    u3la_json_double(&j, U3LA_WEU6_THRESHOLD_MAX_V);
    u3la_json_end_array(&j);

    u3la_json_key(&j, "threshold_dac_range");
    u3la_json_begin_array(&j);
    u3la_json_uint64(&j, U3LA_WEU6_DAC_MIN_CODE);
    u3la_json_uint64(&j, U3LA_WEU6_DAC_MAX_CODE);
    u3la_json_end_array(&j);

    u3la_json_key(&j, "recommended_max_samplerate_hz");
    u3la_json_begin_object(&j);
    u3la_json_kv_uint64(&j, "usb3_16ch", U3LA_WEU6_USB3_REC_MAX_16CH_HZ);
    u3la_json_kv_uint64(&j, "usb3_8ch", U3LA_WEU6_USB3_REC_MAX_8CH_HZ);
    u3la_json_kv_uint64(&j, "usb2_16ch", U3LA_WEU6_USB2_MAX_16CH_HZ);
    u3la_json_kv_uint64(&j, "usb2_8ch", U3LA_WEU6_USB2_MAX_8CH_HZ);
    u3la_json_end_object(&j);
    u3la_json_end_object(&j);

    u3la_json_end_object(&j);
    fflush(stdout);

    sr_dev_close(sdi);
    return 0;
}
