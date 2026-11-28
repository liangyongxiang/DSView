#include "device_config.h"

#include <stdio.h>
#include <string.h>

#include "parse.h"
#include "command_result.h"
#include "device_selected.h"

struct cli_config_spec {
	const char *name;
	int key;
	int datatype;
};

static const struct cli_config_spec cli_config_specs[] = {
	{ "samplerate", SR_CONF_SAMPLERATE, SR_T_UINT64 },
	{ "limit_samples", SR_CONF_LIMIT_SAMPLES, SR_T_UINT64 },
	{ "capture_ratio", SR_CONF_CAPTURE_RATIO, SR_T_UINT64 },
	{ "horiz_triggerpos", SR_CONF_HORIZ_TRIGGERPOS, SR_T_UINT8 },
	{ "timebase", SR_CONF_TIMEBASE, SR_T_UINT64 },
	{ "threshold", SR_CONF_THRESHOLD, SR_T_LIST },
	{ "vth", SR_CONF_VTH, SR_T_FLOAT },
	{ NULL, 0, 0 }
};

enum {
	CLI_VIRTUAL_KEY_MAX_SAMPLES = -100,
	CLI_VIRTUAL_KEY_MAX_DURATION = -101,
	CLI_VIRTUAL_KEY_MAX_SAMPLERATE = -102,
	CLI_VIRTUAL_KEY_SAMPLERATES = -103,
	CLI_VIRTUAL_KEY_HW_CHANNELS = -104,
	CLI_VIRTUAL_KEY_HW_DEPTH = -105,
};

static const struct cli_config_spec cli_virtual_specs[] = {
	{ "max_samples", CLI_VIRTUAL_KEY_MAX_SAMPLES, SR_T_CHAR },
	{ "max_duration", CLI_VIRTUAL_KEY_MAX_DURATION, SR_T_CHAR },
	{ "max_samplerate", CLI_VIRTUAL_KEY_MAX_SAMPLERATE, SR_T_CHAR },
	{ "samplerates", CLI_VIRTUAL_KEY_SAMPLERATES, SR_T_CHAR },
	{ "hw_channels", CLI_VIRTUAL_KEY_HW_CHANNELS, SR_T_CHAR },
	{ "hw_depth", CLI_VIRTUAL_KEY_HW_DEPTH, SR_T_CHAR },
	{ NULL, 0, 0 }
};

static const struct cli_config_spec *find_cli_config_spec(const char *name)
{
	for (int i = 0; cli_config_specs[i].name; i++) {
		if (g_ascii_strcasecmp(cli_config_specs[i].name, name) == 0)
			return &cli_config_specs[i];
	}
	return NULL;
}

static const struct cli_config_spec *find_cli_get_spec(const char *name)
{
	const struct cli_config_spec *spec = find_cli_config_spec(name);

	if (spec)
		return spec;
	for (int i = 0; cli_virtual_specs[i].name; i++) {
		if (g_ascii_strcasecmp(cli_virtual_specs[i].name, name) == 0)
			return &cli_virtual_specs[i];
	}
	return NULL;
}

int cli_device_config_read_value(int key, GVariant **value)
{
	*value = NULL;
	return ds_get_actived_device_config(NULL, NULL, key, value);
}

int cli_device_config_read_u64(int key, uint64_t *value_out)
{
	GVariant *value = NULL;

	if (!value_out)
		return -1;
	if (cli_device_config_read_value(key, &value) != SR_OK || !value)
		return -1;

	*value_out = g_variant_get_uint64(value);
	g_variant_unref(value);
	return 0;
}

int cli_device_config_set_u64(int key, uint64_t value)
{
	return ds_set_actived_device_config(NULL, NULL, key,
					    g_variant_new_uint64(value)) == SR_OK ?
	    0 : -1;
}

static char *config_value_to_text(const struct cli_config_spec *spec,
				  GVariant *value)
{
	GVariant *listv = NULL;
	struct sr_list_item *items;
	int code;

	if (!spec || !value)
		return g_strdup("");

	switch (spec->datatype) {
	case SR_T_UINT64:
		return g_strdup_printf("%llu",
				       (unsigned long long)g_variant_get_uint64(value));
	case SR_T_UINT8:
		return g_strdup_printf("%u", (unsigned)g_variant_get_byte(value));
	case SR_T_FLOAT:
		return g_strdup_printf("%.6g", g_variant_get_double(value));
	case SR_T_LIST:
		code = g_variant_get_int16(value);
		if (ds_get_actived_device_config_list(NULL, spec->key, &listv) == SR_OK &&
		    listv) {
			items = (struct sr_list_item *)(uintptr_t)
				g_variant_get_uint64(listv);
			for (int i = 0; items[i].id >= 0; i++) {
				if (items[i].id == code) {
					char *s = g_strdup(items[i].name);
					g_variant_unref(listv);
					return s;
				}
			}
			g_variant_unref(listv);
		}
		return g_strdup_printf("%d", code);
	default:
		return g_variant_print(value, FALSE);
	}
}

static int config_text_to_variant(const struct cli_config_spec *spec,
				  int dev_mode, const char *text,
				  GVariant **out)
{
	uint64_t u64 = 0;
	double f64;
	char *end = NULL;
	int code;

	*out = NULL;
	if (!spec)
		return -1;

	switch (spec->datatype) {
	case SR_T_UINT64:
		if (sr_parse_sizestring(text, &u64) != SR_OK)
			return -1;
		*out = g_variant_new_uint64(u64);
		return 0;
	case SR_T_UINT8:
		if (sr_parse_sizestring(text, &u64) != SR_OK || u64 > 255)
			return -1;
		*out = g_variant_new_byte((guint8)u64);
		return 0;
	case SR_T_FLOAT:
		f64 = g_ascii_strtod(text, &end);
		if (end == text || *end != '\0')
			return -1;
		*out = g_variant_new_double(f64);
		return 0;
	case SR_T_LIST:
		code = ds_dsl_option_value_to_code(dev_mode, spec->key, text);
		if (code < 0)
			return -1;
		*out = g_variant_new_int16((gint16)code);
		return 0;
	default:
		return -1;
	}
}

typedef int (*cli_config_arg_visitor)(
	const struct cli_config_spec *spec, const char *name,
	const char *value, void *context, const char **error_text_out);

struct cli_apply_config_context {
	int dev_mode;
	GPtrArray *applied_values;
};

struct cli_read_config_context {
	GPtrArray *values;
};

static int visit_config_args(char **argsv, gboolean require_value,
			     const char *invalid_arg_error,
			     cli_config_arg_visitor visitor, void *context,
			     const char **error_text_out)
{
	for (guint i = 0; argsv && argsv[i]; i++) {
		const char *opt_text = argsv[i];
		GHashTable *args =
		    cli_command_parse_generic_arg(opt_text, FALSE, "channel_group");
		GHashTableIter iter;
		gpointer key, value;

		if (!args) {
			if (error_text_out)
				*error_text_out = invalid_arg_error;
			return -1;
		}
		if (g_hash_table_lookup(args, "sigrok_key")) {
			fprintf(stderr, "--channel-group is not supported yet\n");
			g_hash_table_destroy(args);
			if (error_text_out)
				*error_text_out = "--channel-group is not supported yet";
			return -1;
		}

		g_hash_table_iter_init(&iter, args);
		while (g_hash_table_iter_next(&iter, &key, &value)) {
			const char *name = (const char *)key;
			const char *text = (const char *)value;
			const struct cli_config_spec *spec = require_value ?
				find_cli_config_spec(name) : find_cli_get_spec(name);

			if (!spec) {
				fprintf(stderr, "unknown device option: %s\n", name);
				g_hash_table_destroy(args);
				if (error_text_out)
					*error_text_out = "unknown device option";
				return -1;
			}
			if (require_value && (!text || !*text)) {
				fprintf(stderr, "option needs a value: %s\n", name);
				g_hash_table_destroy(args);
				if (error_text_out)
					*error_text_out = "option needs a value";
				return -1;
			}
			if (visitor(spec, name, text, context, error_text_out) != 0) {
				g_hash_table_destroy(args);
				return -1;
			}
		}

		g_hash_table_destroy(args);
	}

	return 0;
}

static int apply_config_arg(const struct cli_config_spec *spec,
			    const char *name, const char *value,
			    void *context, const char **error_text_out)
{
	struct cli_apply_config_context *apply_context =
	    (struct cli_apply_config_context *)context;
	GVariant *gvar = NULL;

	if (config_text_to_variant(spec, apply_context ? apply_context->dev_mode : LOGIC,
				   value, &gvar) != 0) {
		fprintf(stderr, "invalid value for %s: %s\n",
			name, value ? value : "");
		if (error_text_out)
			*error_text_out = "invalid device option value";
		return -1;
	}
	if (ds_set_actived_device_config(NULL, NULL, spec->key, gvar) != SR_OK) {
		fprintf(stderr, "failed to set %s\n", name);
		if (error_text_out)
			*error_text_out = "failed to apply --config values";
		return -1;
	}
	if (apply_context && apply_context->applied_values) {
		cli_support_command_result_named_values_add(
		    apply_context->applied_values, name, value);
	}
	return 0;
}

static char *format_samplerate_list(const uint64_t *rates, size_t count)
{
	GString *buf = g_string_new(NULL);

	for (size_t i = 0; i < count; i++) {
		if (i > 0)
			g_string_append_c(buf, ',');
		if (rates[i] >= 1000000000ULL && rates[i] % 1000000000ULL == 0)
			g_string_append_printf(buf, "%lluG",
					       (unsigned long long)(rates[i] / 1000000000ULL));
		else if (rates[i] >= 1000000ULL && rates[i] % 1000000ULL == 0)
			g_string_append_printf(buf, "%lluM",
					       (unsigned long long)(rates[i] / 1000000ULL));
		else if (rates[i] >= 1000ULL && rates[i] % 1000ULL == 0)
			g_string_append_printf(buf, "%lluK",
					       (unsigned long long)(rates[i] / 1000ULL));
		else
			g_string_append_printf(buf, "%llu",
					       (unsigned long long)rates[i]);
	}
	return g_string_free(buf, FALSE);
}

static int read_requested_config_arg(const struct cli_config_spec *spec,
				     const char *name, const char *value,
				     void *context, const char **error_text_out)
{
	struct cli_read_config_context *read_context =
	    (struct cli_read_config_context *)context;
	GVariant *current_value = NULL;
	char *text = NULL;

	(void)value;
	(void)error_text_out;

	if (spec->key < 0) {
		struct cli_device_limits limits;

		memset(&limits, 0, sizeof(limits));
		if (cli_device_config_query_limits(&limits) != 0) {
			fprintf(stderr, "failed to get %s\n", name);
			return 0;
		}
		switch (spec->key) {
		case CLI_VIRTUAL_KEY_MAX_SAMPLES:
			text = g_strdup_printf("%llu",
					       (unsigned long long)limits.max_samples);
			break;
		case CLI_VIRTUAL_KEY_MAX_DURATION:
			text = g_strdup_printf("%.3fs",
					       (double)limits.max_duration_ms / 1000.0);
			break;
		case CLI_VIRTUAL_KEY_MAX_SAMPLERATE:
			text = g_strdup_printf("%llu",
					       (unsigned long long)limits.max_samplerate);
			break;
		case CLI_VIRTUAL_KEY_SAMPLERATES:
			text = format_samplerate_list(limits.supported_samplerates,
						      limits.supported_samplerate_count);
			break;
		case CLI_VIRTUAL_KEY_HW_CHANNELS:
			text = g_strdup_printf("%d", limits.hw_channels);
			break;
		case CLI_VIRTUAL_KEY_HW_DEPTH:
			text = g_strdup_printf("%llu",
					       (unsigned long long)limits.hw_depth_samples);
			break;
		default:
			break;
		}
		cli_device_limits_clear(&limits);
		if (!text)
			return 0;
		printf("%s: %s\n", name, text);
		cli_support_command_result_named_values_add(read_context->values, name,
							 text);
		g_free(text);
		return 0;
	}

	if (cli_device_config_read_value(spec->key, &current_value) != SR_OK ||
	    !current_value) {
		fprintf(stderr, "failed to get %s\n", name);
		return 0;
	}

	text = config_value_to_text(spec, current_value);
	printf("%s: %s\n", name, text);
	cli_support_command_result_named_values_add(read_context->values, name,
						 text);
	g_free(text);
	g_variant_unref(current_value);
	return 0;
}

static uint64_t compute_guard_limit_samples(uint64_t samplerate,
					    uint64_t time_msec)
{
	uint64_t expected_samples;
	uint64_t seconds;
	uint64_t rem_msec;
	uint64_t rem_samples;

	if (!samplerate || !time_msec)
		return 1;

	seconds = time_msec / 1000ULL;
	rem_msec = time_msec % 1000ULL;

	if (seconds > 0 && samplerate > UINT64_MAX / seconds)
		expected_samples = UINT64_MAX;
	else
		expected_samples = samplerate * seconds;

	rem_samples = (samplerate / 1000ULL) * rem_msec;
	rem_samples += ((samplerate % 1000ULL) * rem_msec) / 1000ULL;

	if (expected_samples > UINT64_MAX - rem_samples)
		expected_samples = UINT64_MAX;
	else
		expected_samples += rem_samples;

	/* F2(2026-07-27): 解除 2^32 硬顶。原实现(expected*8 封顶 2^32)把 >134s@4MHz
	 * 的采集截到 17.9min; 设备 FPGA 计数器物理上限为 2^32x16 样本(≈4.8h@4MHz),
	 * guard limit 改为期望值 +10% 余量(覆盖 Windows 轮询节拍缺陷的漏尾率)。 */
	if (!expected_samples)
		expected_samples = 1;
	if (expected_samples > (UINT64_MAX / 11ULL) * 10ULL)
		return UINT64_MAX;
	return expected_samples + expected_samples / 10ULL;
}

uint64_t cli_device_config_capture_expected_samples(uint64_t limit_samples,
						    uint64_t samplerate,
						    uint64_t time_msec)
{
	if (limit_samples)
		return limit_samples;
	if (!samplerate || !time_msec)
		return 0;
	return samplerate * (time_msec / 1000ULL) +
		samplerate * (time_msec % 1000ULL) / 1000ULL;
}

int cli_device_config_capture_is_truncated(uint64_t sample_count,
					   uint64_t expected_samples,
					   int user_stop_requested)
{
	/* 用户主动早停(CTRL_BREAK/SIGTERM)豁免: 早停时样本必然少于整窗期望,
	 * 是合法用法而非截断故障; 无期望基线(无 limit 无 time)同样不判。 */
	if (user_stop_requested || !expected_samples)
		return 0;
	return sample_count < expected_samples - expected_samples / 10ULL;
}

int cli_device_config_read_named_text(const char *name, char **text_out)
{
	const struct cli_config_spec *spec;
	GVariant *value = NULL;

	if (!text_out)
		return -1;
	*text_out = NULL;

	spec = find_cli_config_spec(name);
	if (!spec)
		return -1;
	if (cli_device_config_read_value(spec->key, &value) != SR_OK || !value)
		return -2;

	*text_out = config_value_to_text(spec, value);
	g_variant_unref(value);
	return 0;
}

GPtrArray *cli_device_config_current_values_new(void)
{
	GPtrArray *values = cli_support_command_result_named_values_new();

	for (int i = 0; cli_config_specs[i].name; i++) {
		GVariant *value = NULL;
		char *text;

		if (cli_device_config_read_value(cli_config_specs[i].key, &value) !=
		    SR_OK || !value)
			continue;

		text = config_value_to_text(&cli_config_specs[i], value);
		cli_support_command_result_named_values_add(values,
						cli_config_specs[i].name,
						text);
		g_free(text);
		g_variant_unref(value);
	}

	return values;
}

int cli_device_config_apply_args(const struct cli_selected_device *device,
				 char **config_args,
				 GPtrArray **applied_values_out,
				 const char **error_text_out)
{
	struct cli_apply_config_context apply_context;
	GPtrArray *applied_values = NULL;
	int rc;

	if (error_text_out)
		*error_text_out = NULL;
	if (applied_values_out)
		*applied_values_out = NULL;
	if (!device) {
		if (error_text_out)
			*error_text_out = "missing device configuration target";
		return -1;
	}

	if (applied_values_out)
		applied_values = cli_support_command_result_named_values_new();
	apply_context.dev_mode = device->mode;
	apply_context.applied_values = applied_values;

	rc = visit_config_args(config_args, TRUE, "invalid --config argument",
			       apply_config_arg, &apply_context,
			       error_text_out);
	if (rc != 0) {
		if (applied_values)
			g_ptr_array_free(applied_values, TRUE);
		return -1;
	}

	if (applied_values_out)
		*applied_values_out = applied_values;
	return 0;
}

int cli_device_config_read_requested_values(char **get_args,
					    GPtrArray **values_out,
					    const char **error_text_out)
{
	struct cli_read_config_context read_context;
	GPtrArray *values;

	if (error_text_out)
		*error_text_out = NULL;
	if (!values_out) {
		if (error_text_out)
			*error_text_out = "missing device configuration result";
		return -1;
	}
	*values_out = NULL;

	values = cli_support_command_result_named_values_new();
	read_context.values = values;
	if (visit_config_args(get_args, FALSE, "invalid --get argument",
			      read_requested_config_arg, &read_context,
			      error_text_out) != 0) {
		g_ptr_array_free(values, TRUE);
		return -1;
	}

	*values_out = values;
	return 0;
}

void cli_device_limits_clear(struct cli_device_limits *limits)
{
	if (!limits)
		return;
	g_free(limits->supported_samplerates);
	memset(limits, 0, sizeof(*limits));
}

uint64_t cli_device_config_max_stream_samples(void)
{
	return ((uint64_t)0xFFFFFFFFULL << 4) & ~63ULL;
}

uint64_t cli_device_config_max_duration_ms(uint64_t max_samples,
					   uint64_t samplerate)
{
	uint64_t secs;
	uint64_t rem;

	if (!max_samples || !samplerate)
		return 0;
	secs = max_samples / samplerate;
	rem = max_samples % samplerate;
	if (secs > UINT64_MAX / 1000ULL)
		return UINT64_MAX;
	return secs * 1000ULL + (rem * 1000ULL) / samplerate;
}

int cli_device_config_validate_samplerate_in_list(uint64_t requested_rate,
						  const uint64_t *rates,
						  size_t count,
						  const char **error_text_out)
{
	static char rate_err_buf[512];
	char *list_text;

	if (error_text_out)
		*error_text_out = NULL;
	if (!requested_rate || !rates || count == 0)
		return 0;

	for (size_t i = 0; i < count; i++) {
		if (rates[i] == requested_rate)
			return 0;
	}

	list_text = format_samplerate_list(rates, count);
	snprintf(rate_err_buf, sizeof(rate_err_buf),
		 "unsupported samplerate %llu Hz for current channel mode (max %llu Hz); supported: %s",
		 (unsigned long long)requested_rate,
		 (unsigned long long)rates[count - 1],
		 list_text ? list_text : "");
	g_free(list_text);
	if (error_text_out)
		*error_text_out = rate_err_buf;
	return -1;
}

int cli_device_config_check_sample_budget(uint64_t requested_samples,
					  uint64_t max_samples,
					  uint64_t samplerate,
					  const char **error_text_out)
{
	static char limit_err_buf[256];
	uint64_t max_dur_ms;

	if (error_text_out)
		*error_text_out = NULL;
	if (!requested_samples || !max_samples || requested_samples <= max_samples)
		return 0;

	max_dur_ms = cli_device_config_max_duration_ms(max_samples, samplerate);
	if (samplerate > 0 && max_dur_ms > 0) {
		snprintf(limit_err_buf, sizeof(limit_err_buf),
			 "requested %llu samples exceeds device limit %llu samples (max %.3fs at %llu Hz)",
			 (unsigned long long)requested_samples,
			 (unsigned long long)max_samples,
			 (double)max_dur_ms / 1000.0,
			 (unsigned long long)samplerate);
	} else {
		snprintf(limit_err_buf, sizeof(limit_err_buf),
			 "requested %llu samples exceeds device limit %llu samples",
			 (unsigned long long)requested_samples,
			 (unsigned long long)max_samples);
	}
	if (error_text_out)
		*error_text_out = limit_err_buf;
	return -1;
}

int cli_device_config_query_limits(struct cli_device_limits *limits_out)
{
	GVariant *val = NULL;
	GVariant *list_val = NULL;
	gboolean has_hw_depth = FALSE;

	if (!limits_out)
		return -1;
	memset(limits_out, 0, sizeof(*limits_out));

	if (cli_device_config_read_u64(SR_CONF_SAMPLERATE,
				       &limits_out->samplerate) != 0)
		limits_out->samplerate = 0;

	if (cli_device_config_read_value(SR_CONF_STREAM, &val) == SR_OK && val) {
		limits_out->stream_mode = g_variant_get_boolean(val);
		g_variant_unref(val);
		val = NULL;
	}
	if (cli_device_config_read_value(SR_CONF_USB_SPEED, &val) == SR_OK && val) {
		int spd = g_variant_get_int32(val);

		if (spd == 4)
			snprintf(limits_out->usb_speed, sizeof(limits_out->usb_speed), "SuperSpeed");
		else if (spd == 3)
			snprintf(limits_out->usb_speed, sizeof(limits_out->usb_speed), "HighSpeed");
		else
			snprintf(limits_out->usb_speed, sizeof(limits_out->usb_speed), "speed-%d", spd);
		g_variant_unref(val);
		val = NULL;
	}
	if (cli_device_config_read_value(SR_CONF_VLD_CH_NUM, &val) == SR_OK && val) {
		limits_out->hw_channels = (int)g_variant_get_int16(val);
		g_variant_unref(val);
		val = NULL;
	}
	if (cli_device_config_read_u64(SR_CONF_HW_DEPTH,
				       &limits_out->hw_depth_samples) == 0 &&
	    limits_out->hw_depth_samples > 0) {
		has_hw_depth = TRUE;
	}

	if (ds_get_actived_device_config_list(NULL, SR_CONF_SAMPLERATE,
					      &list_val) == SR_OK && list_val) {
		GVariant *rates_v = g_variant_lookup_value(list_val, "samplerates",
							   G_VARIANT_TYPE("at"));
		if (rates_v) {
			gsize n = 0;
			const uint64_t *arr = (const uint64_t *)
				g_variant_get_fixed_array(rates_v, &n, sizeof(uint64_t));
			if (arr && n > 0) {
				limits_out->supported_samplerates =
					g_malloc(n * sizeof(uint64_t));
				memcpy(limits_out->supported_samplerates, arr,
				       n * sizeof(uint64_t));
				limits_out->supported_samplerate_count = (size_t)n;
				limits_out->max_samplerate = arr[n - 1];
			}
			g_variant_unref(rates_v);
		}
		g_variant_unref(list_val);
	}

	if (has_hw_depth) {
		limits_out->max_samples = limits_out->stream_mode ?
			cli_device_config_max_stream_samples() :
			limits_out->hw_depth_samples;
		limits_out->max_duration_ms = cli_device_config_max_duration_ms(
			limits_out->max_samples, limits_out->samplerate);
		limits_out->valid = TRUE;
	} else if (limits_out->supported_samplerate_count > 0) {
		limits_out->valid = TRUE;
	}

	return 0;
}

int cli_device_config_validate_active_samplerate(uint64_t requested_rate,
						 const char **error_text_out)
{
	struct cli_device_limits limits;
	int rc;

	if (error_text_out)
		*error_text_out = NULL;
	if (!requested_rate)
		return 0;

	if (cli_device_config_query_limits(&limits) != 0 ||
	    limits.supported_samplerate_count == 0) {
		cli_device_limits_clear(&limits);
		return 0;
	}

	rc = cli_device_config_validate_samplerate_in_list(
		requested_rate, limits.supported_samplerates,
		limits.supported_samplerate_count, error_text_out);
	cli_device_limits_clear(&limits);
	return rc;
}

int cli_device_config_args_specify_samplerate(char **config_args,
					      uint64_t *samplerate_out)
{
	int found = 0;

	if (samplerate_out)
		*samplerate_out = 0;
	for (guint i = 0; config_args && config_args[i]; i++) {
		GHashTable *args = cli_command_parse_generic_arg(
			config_args[i], FALSE, "channel_group");
		GHashTableIter iter;
		gpointer key, value;

		if (!args)
			continue;
		g_hash_table_iter_init(&iter, args);
		while (g_hash_table_iter_next(&iter, &key, &value)) {
			if (g_ascii_strcasecmp((const char *)key, "samplerate") == 0 &&
			    value && *(const char *)value) {
				uint64_t u64 = 0;

				if (sr_parse_sizestring((const char *)value, &u64) == SR_OK) {
					found = 1;
					if (samplerate_out)
						*samplerate_out = u64;
				}
			}
		}
		g_hash_table_destroy(args);
	}
	return found;
}

int cli_device_config_prepare_live_capture(
	const struct cli_device_capture_config_request *request,
	struct cli_device_capture_config_state *state_out,
	const char **error_text_out)
{
	struct cli_device_limits limits;
	uint64_t configured_limit_samples = 0;
	uint64_t expected_samples = 0;

	if (error_text_out)
		*error_text_out = NULL;
	if (!request || !state_out) {
		if (error_text_out)
			*error_text_out = "missing live capture config request";
		return -1;
	}

	state_out->hardware_limit_samples = 0;
	state_out->runtime_limit_samples = 0;
	state_out->device_max_samples = 0;

	if (cli_device_config_query_limits(&limits) == 0 && limits.max_samples > 0)
		state_out->device_max_samples = limits.max_samples;
	cli_device_limits_clear(&limits);

	if (request->requested_sample_limit > 0) {
		state_out->hardware_limit_samples = request->requested_sample_limit;
		state_out->runtime_limit_samples = request->requested_sample_limit;
	} else if (request->time_msec > 0) {
		state_out->hardware_limit_samples =
		    compute_guard_limit_samples(request->samplerate,
						request->time_msec);
	} else if (cli_device_config_read_u64(SR_CONF_LIMIT_SAMPLES,
					     &configured_limit_samples) == 0) {
		state_out->hardware_limit_samples = configured_limit_samples;
		state_out->runtime_limit_samples = configured_limit_samples;
	}

	if (state_out->hardware_limit_samples == 0)
		state_out->hardware_limit_samples = 1000000ULL;
	if (request->requested_sample_limit == 0 && request->time_msec == 0)
		state_out->runtime_limit_samples =
		    state_out->hardware_limit_samples;

	expected_samples = cli_device_config_capture_expected_samples(
		request->requested_sample_limit, request->samplerate,
		request->time_msec);
	if (!expected_samples)
		expected_samples = state_out->runtime_limit_samples;
	if (state_out->device_max_samples > 0) {
		if (cli_device_config_check_sample_budget(
			expected_samples, state_out->device_max_samples,
			request->samplerate, error_text_out) != 0)
			return -1;
		if (state_out->hardware_limit_samples > state_out->device_max_samples)
			state_out->hardware_limit_samples = state_out->device_max_samples;
	}

	if (cli_device_config_set_u64(SR_CONF_LIMIT_SAMPLES,
				      state_out->hardware_limit_samples) != 0) {
		if (error_text_out)
			*error_text_out = "failed to set limit_samples";
		return -1;
	}
	(void)cli_device_config_set_u64(SR_CONF_CAPTURE_RATIO,
					request->capture_ratio);

	return 0;
}
