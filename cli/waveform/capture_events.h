#ifndef DSVIEW_CLI_CAPTURE_EVENTS_H
#define DSVIEW_CLI_CAPTURE_EVENTS_H

#include <glib.h>
#include <stdint.h>

enum cli_capture_lifecycle_state {
	CLI_CAPTURE_STATE_ARMED = 0,
	CLI_CAPTURE_STATE_SAMPLING,
	CLI_CAPTURE_STATE_STOPPING,
	CLI_CAPTURE_STATE_DONE,
};

enum cli_stdin_control_cmd {
	CLI_STDIN_CMD_NONE = 0,
	CLI_STDIN_CMD_STOP,
	CLI_STDIN_CMD_STATUS,
};

struct cli_capture_timestamp {
	char ts[40];
	uint64_t epoch_ms;
	uint64_t mono_ms;
	uint64_t mono_us;
};

struct cli_capture_done_event_info {
	gboolean success;
	const char *stop_reason;
	uint64_t samples;
	uint64_t samplerate;
	uint64_t duration_ms;
	const char *file;
	gboolean file_written;
	gboolean complete;
	const char *error_text;
};

const char *cli_capture_state_name(enum cli_capture_lifecycle_state state);
enum cli_stdin_control_cmd cli_capture_parse_stdin_command(const char *line);
void cli_capture_timestamp_now(struct cli_capture_timestamp *out);

char *cli_capture_format_armed_json(const struct cli_capture_timestamp *ts,
				    uint64_t samplerate,
				    int hw_channels,
				    const char *file);
char *cli_capture_format_started_json(const struct cli_capture_timestamp *ts,
				      uint64_t samplerate,
				      int hw_channels);
char *cli_capture_format_status_json(const struct cli_capture_timestamp *ts,
				     enum cli_capture_lifecycle_state state,
				     uint64_t samples,
				     uint64_t samplerate,
				     uint64_t duration_ms);
char *cli_capture_format_done_json(const struct cli_capture_timestamp *ts,
				   const struct cli_capture_done_event_info *info);

#endif
