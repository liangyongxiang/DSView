#ifndef DSVIEW_CLI_DEVICE_CONFIG_H
#define DSVIEW_CLI_DEVICE_CONFIG_H

#include <stdint.h>
#include <glib.h>

struct cli_selected_device;

struct cli_device_capture_config_request {
	uint64_t samplerate;
	uint64_t requested_sample_limit;
	uint64_t time_msec;
	uint64_t capture_ratio;
};

struct cli_device_capture_config_state {
	uint64_t hardware_limit_samples;
	uint64_t runtime_limit_samples;
	uint64_t device_max_samples;
};

struct cli_device_limits {
	gboolean valid;
	gboolean stream_mode;
	char usb_speed[32];
	int hw_channels;
	uint64_t hw_depth_samples;
	uint64_t samplerate;
	uint64_t max_samplerate;
	uint64_t max_samples;
	uint64_t max_duration_ms;
	uint64_t *supported_samplerates;
	size_t supported_samplerate_count;
};

void cli_device_limits_clear(struct cli_device_limits *limits);
uint64_t cli_device_config_max_stream_samples(void);
uint64_t cli_device_config_max_duration_ms(uint64_t max_samples,
					   uint64_t samplerate);
int cli_device_config_validate_samplerate_in_list(uint64_t requested_rate,
						  const uint64_t *rates,
						  size_t count,
						  const char **error_text_out);
int cli_device_config_check_sample_budget(uint64_t requested_samples,
					  uint64_t max_samples,
					  uint64_t samplerate,
					  const char **error_text_out);
int cli_device_config_query_limits(struct cli_device_limits *limits_out);
int cli_device_config_validate_active_samplerate(uint64_t requested_rate,
						 const char **error_text_out);
int cli_device_config_args_specify_samplerate(char **config_args,
					      uint64_t *samplerate_out);

int cli_device_config_read_value(int key, GVariant **value);
int cli_device_config_read_u64(int key, uint64_t *value_out);
int cli_device_config_set_u64(int key, uint64_t value);
int cli_device_config_read_named_text(const char *name, char **text_out);
GPtrArray *cli_device_config_current_values_new(void);
int cli_device_config_apply_args(const struct cli_selected_device *device,
				 char **config_args,
				 GPtrArray **applied_values_out,
				 const char **error_text_out);
int cli_device_config_read_requested_values(char **get_args,
					    GPtrArray **values_out,
					    const char **error_text_out);
int cli_device_config_prepare_live_capture(
	const struct cli_device_capture_config_request *request,
	struct cli_device_capture_config_state *state_out,
	const char **error_text_out);

/* 采集期望样本数: 显式 limit_samples 优先, 否则 samplerate × time_msec;
 * 两者皆无返回 0(无期望基线, 不做截断判定)。 */
uint64_t cli_device_config_capture_expected_samples(uint64_t limit_samples,
						    uint64_t samplerate,
						    uint64_t time_msec);

/* 截断判定: 实际样本数 < 期望 90% 即截断; 用户主动早停或无期望基线时豁免。 */
int cli_device_config_capture_is_truncated(uint64_t sample_count,
					   uint64_t expected_samples,
					   int user_stop_requested);

#endif
