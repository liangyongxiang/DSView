#include <stdio.h>
#include <string.h>

#include "channel_selection_state.h"
#include "command_internal.h"
#include "command_result.h"
#include "device_config.h"
#include "device_selected.h"
#include "logic_source.h"

int show_run(const struct cli_command_shape *shape)
{
	struct cli_selected_device device;
	struct cli_device_limits limits;
	struct cli_device_limits_json limits_json;
	struct channel_selection_state channel_state;
	GPtrArray *configs;
	const char *json_file = shape ? shape->json_file : NULL;
	const char *config_error = NULL;
	int n_ch;
	int rc = 1;

	cli_device_selected_init(&device);
	memset(&limits, 0, sizeof(limits));
	memset(&limits_json, 0, sizeof(limits_json));
	if (cli_device_selected_open_live_ex(&device,
					     shape ? shape->driver_spec : NULL,
					     shape ? shape->serial : NULL,
					     NULL) != 0) {
		cli_support_command_result_write_error_json(json_file, "show",
					 "failed to open selected device");
		return 1;
	}

	if (shape && shape->channels && *shape->channels) {
		cli_source_channel_selection_reset_defaults(&channel_state);
		if (cli_source_channel_selection_parse(&channel_state,
						       shape->channels) != 0) {
			cli_support_command_result_write_error_json(
				json_file, "show", "invalid channel selection");
			goto done;
		}
		(void)cli_source_logic_select_channel_mode(&channel_state);
	}
	if (shape && shape->configs &&
	    cli_device_config_apply_args(&device, shape->configs, NULL,
					 &config_error) != 0) {
		cli_support_command_result_write_error_json(
			json_file, "show",
			config_error ? config_error : "failed to apply --config values");
		goto done;
	}

	n_ch = device.info.di ? (int)g_slist_length(device.info.di->channels) : 0;

	printf("Driver: %s\n", device.info.driver_name);
	printf("Device: %s\n", device.info.name);
	if (device.serial[0])
		printf("Serial: %s\n", device.serial);
	if (device.usb_path[0])
		printf("USB Path: %s\n", device.usb_path);
	if (device.conn[0])
		printf("Connection: %s\n", device.conn);
	printf("Index: %d\n", device.dev_index);
	printf("Mode: %s\n", cli_device_selected_mode_name(device.mode));
	printf("Channels: %d\n", n_ch);
	printf("Current stage-1 config values:\n");

	configs = cli_device_config_current_values_new();
	for (guint i = 0; i < configs->len; i++) {
		const struct cli_named_value *entry = g_ptr_array_index(configs, i);

		printf("  %s = %s\n", entry->name, entry->value);
	}

	if (cli_device_config_query_limits(&limits) == 0 && limits.valid) {
		printf("Device limits:\n");
		printf("  stream_mode = %s\n", limits.stream_mode ? "true" : "false");
		if (limits.usb_speed[0])
			printf("  usb_speed = %s\n", limits.usb_speed);
		if (limits.hw_channels > 0)
			printf("  hw_channels = %d\n", limits.hw_channels);
		if (limits.max_samplerate > 0)
			printf("  max_samplerate = %llu\n",
			       (unsigned long long)limits.max_samplerate);
		if (limits.max_samples > 0) {
			printf("  max_samples = %llu\n",
			       (unsigned long long)limits.max_samples);
			printf("  max_duration = %.3fs\n",
			       (double)limits.max_duration_ms / 1000.0);
		}
		limits_json.valid = limits.valid;
		limits_json.stream_mode = limits.stream_mode;
		limits_json.usb_speed = limits.usb_speed;
		limits_json.hw_channels = limits.hw_channels;
		limits_json.hw_depth_samples = limits.hw_depth_samples;
		limits_json.samplerate = limits.samplerate;
		limits_json.max_samplerate = limits.max_samplerate;
		limits_json.max_samples = limits.max_samples;
		limits_json.max_duration_ms = limits.max_duration_ms;
		limits_json.supported_samplerates = limits.supported_samplerates;
		limits_json.supported_samplerate_count = limits.supported_samplerate_count;
	}

	cli_support_command_result_write_show_json_ex(
		json_file, device.dev_index, (uint64_t)device.info.handle,
		device.info.name, device.info.driver_name,
		device.info.driver_name,
		device.serial[0] ? device.serial : NULL,
		device.usb_path[0] ? device.usb_path : NULL,
		device.conn[0] ? device.conn : NULL,
		cli_device_selected_mode_name(device.mode),
		n_ch, configs, limits_json.valid ? &limits_json : NULL);
	g_ptr_array_free(configs, TRUE);
	rc = 0;

done:
	cli_device_limits_clear(&limits);
	cli_device_selected_close(&device);
	return rc;
}
