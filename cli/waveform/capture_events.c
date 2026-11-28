#include "capture_events.h"
#include "json.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

const char *cli_capture_state_name(enum cli_capture_lifecycle_state state)
{
	switch (state) {
	case CLI_CAPTURE_STATE_ARMED:
		return "armed";
	case CLI_CAPTURE_STATE_SAMPLING:
		return "sampling";
	case CLI_CAPTURE_STATE_STOPPING:
		return "stopping";
	case CLI_CAPTURE_STATE_DONE:
		return "done";
	default:
		return "unknown";
	}
}

enum cli_stdin_control_cmd cli_capture_parse_stdin_command(const char *line)
{
	char *copy;
	char *trimmed;
	enum cli_stdin_control_cmd cmd = CLI_STDIN_CMD_NONE;

	if (!line || !*line)
		return CLI_STDIN_CMD_NONE;

	copy = g_strdup(line);
	if (!copy)
		return CLI_STDIN_CMD_NONE;
	trimmed = g_strstrip(copy);
	if (g_ascii_strcasecmp(trimmed, "stop") == 0 ||
	    g_ascii_strcasecmp(trimmed, "quit") == 0) {
		cmd = CLI_STDIN_CMD_STOP;
	} else if (g_ascii_strcasecmp(trimmed, "status") == 0) {
		cmd = CLI_STDIN_CMD_STATUS;
	}
	g_free(copy);
	return cmd;
}

void cli_capture_timestamp_now(struct cli_capture_timestamp *out)
{
	gint64 real_us;
	gint64 mono_us;
	time_t secs;
	int ms;
	struct tm tm_utc;

	if (!out)
		return;

	memset(out, 0, sizeof(*out));
	real_us = g_get_real_time();
	mono_us = g_get_monotonic_time();
	secs = (time_t)(real_us / 1000000LL);
	ms = (int)((real_us % 1000000LL) / 1000LL);
	if (ms < 0)
		ms = 0;

	out->epoch_ms = real_us > 0 ? (uint64_t)(real_us / 1000LL) : 0ULL;
	out->mono_us = mono_us > 0 ? (uint64_t)mono_us : 0ULL;
	out->mono_ms = out->mono_us / 1000ULL;

	memset(&tm_utc, 0, sizeof(tm_utc));
#ifdef _WIN32
	gmtime_s(&tm_utc, &secs);
#else
	gmtime_r(&secs, &tm_utc);
#endif
	snprintf(out->ts, sizeof(out->ts), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
		 tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
		 tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms);
}

static struct cli_support_json_value *new_event_envelope(
	const char *event_name, const struct cli_capture_timestamp *ts)
{
	struct cli_support_json_value *obj = cli_support_json_new_object();

	if (!obj)
		return NULL;
	cli_support_json_object_set_string(obj, "event", event_name ? event_name : "");
	cli_support_json_object_set_string(obj, "ts", ts ? ts->ts : "");
	cli_support_json_object_set_uint64(obj, "epoch_ms", ts ? ts->epoch_ms : 0ULL);
	cli_support_json_object_set_uint64(obj, "mono_ms", ts ? ts->mono_ms : 0ULL);
	cli_support_json_object_set_uint64(obj, "mono_us", ts ? ts->mono_us : 0ULL);
	return obj;
}

static char *render_and_free(struct cli_support_json_value *obj)
{
	char *text;

	if (!obj)
		return NULL;
	text = cli_support_json_render(obj);
	cli_support_json_value_free(obj);
	return text;
}

char *cli_capture_format_armed_json(const struct cli_capture_timestamp *ts,
				    uint64_t samplerate,
				    int hw_channels,
				    const char *file)
{
	struct cli_support_json_value *obj = new_event_envelope("armed", ts);

	if (!obj)
		return NULL;
	cli_support_json_object_set_uint64(obj, "samplerate", samplerate);
	cli_support_json_object_set_int(obj, "hw_channels", hw_channels);
	if (file && *file)
		cli_support_json_object_set_string(obj, "file", file);
	return render_and_free(obj);
}

char *cli_capture_format_started_json(const struct cli_capture_timestamp *ts,
				      uint64_t samplerate,
				      int hw_channels)
{
	struct cli_support_json_value *obj = new_event_envelope("sampling-started", ts);

	if (!obj)
		return NULL;
	cli_support_json_object_set_uint64(obj, "samplerate", samplerate);
	cli_support_json_object_set_int(obj, "hw_channels", hw_channels);
	return render_and_free(obj);
}

char *cli_capture_format_status_json(const struct cli_capture_timestamp *ts,
				     enum cli_capture_lifecycle_state state,
				     uint64_t samples,
				     uint64_t samplerate,
				     uint64_t duration_ms)
{
	struct cli_support_json_value *obj = new_event_envelope("status", ts);

	if (!obj)
		return NULL;
	cli_support_json_object_set_string(obj, "state", cli_capture_state_name(state));
	cli_support_json_object_set_uint64(obj, "samples", samples);
	cli_support_json_object_set_uint64(obj, "samplerate", samplerate);
	cli_support_json_object_set_uint64(obj, "duration_ms", duration_ms);
	return render_and_free(obj);
}

char *cli_capture_format_done_json(const struct cli_capture_timestamp *ts,
				   const struct cli_capture_done_event_info *info)
{
	struct cli_support_json_value *obj = new_event_envelope("done", ts);

	if (!obj)
		return NULL;
	cli_support_json_object_set_bool(obj, "success", info ? info->success : FALSE);
	cli_support_json_object_set_string(obj, "stop_reason",
					   (info && info->stop_reason) ? info->stop_reason : "error");
	cli_support_json_object_set_uint64(obj, "samples", info ? info->samples : 0ULL);
	cli_support_json_object_set_uint64(obj, "samplerate", info ? info->samplerate : 0ULL);
	cli_support_json_object_set_uint64(obj, "duration_ms", info ? info->duration_ms : 0ULL);
	cli_support_json_object_set_string(obj, "file",
					   (info && info->file) ? info->file : "");
	cli_support_json_object_set_bool(obj, "file_written",
					 info ? info->file_written : FALSE);
	cli_support_json_object_set_bool(obj, "complete",
					 info ? info->complete : FALSE);
	if (info && !info->success && info->error_text && *info->error_text)
		cli_support_json_object_set_string(obj, "error", info->error_text);
	return render_and_free(obj);
}
