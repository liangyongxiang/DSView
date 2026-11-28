#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture_events.h"

static void fail_test(const char *name, const char *message)
{
	fprintf(stderr, "[FAIL] %s: %s\n", name, message);
	exit(1);
}

static void expect_true(const char *name, int condition, const char *message)
{
	if (!condition)
		fail_test(name, message);
}

static void expect_text(const char *name, const char *expected,
			const char *actual)
{
	if (g_strcmp0(expected, actual) != 0) {
		fprintf(stderr, "[FAIL] %s: expected \"%s\", got \"%s\"\n",
			name, expected ? expected : "(null)",
			actual ? actual : "(null)");
		exit(1);
	}
}

static void test_stdin_command_parsing(void)
{
	expect_true("cmd_stop",
		    cli_capture_parse_stdin_command("stop") == CLI_STDIN_CMD_STOP,
		    "stop should parse");
	expect_true("cmd_stop_ws",
		    cli_capture_parse_stdin_command("  STOP \r\n") == CLI_STDIN_CMD_STOP,
		    "trimmed uppercase STOP should parse");
	expect_true("cmd_quit",
		    cli_capture_parse_stdin_command("quit") == CLI_STDIN_CMD_STOP,
		    "quit should parse as stop");
	expect_true("cmd_status",
		    cli_capture_parse_stdin_command("status") == CLI_STDIN_CMD_STATUS,
		    "status should parse");
	expect_true("cmd_status_ws",
		    cli_capture_parse_stdin_command("\tSTATUS\n") == CLI_STDIN_CMD_STATUS,
		    "trimmed uppercase STATUS should parse");
	expect_true("cmd_empty",
		    cli_capture_parse_stdin_command("   ") == CLI_STDIN_CMD_NONE,
		    "blank line should be none");
	expect_true("cmd_unknown",
		    cli_capture_parse_stdin_command("ping") == CLI_STDIN_CMD_NONE,
		    "unknown command should be none");
}

static void test_state_names(void)
{
	expect_text("state_armed", "armed",
		    cli_capture_state_name(CLI_CAPTURE_STATE_ARMED));
	expect_text("state_sampling", "sampling",
		    cli_capture_state_name(CLI_CAPTURE_STATE_SAMPLING));
	expect_text("state_stopping", "stopping",
		    cli_capture_state_name(CLI_CAPTURE_STATE_STOPPING));
	expect_text("state_done", "done",
		    cli_capture_state_name(CLI_CAPTURE_STATE_DONE));
}

static void test_timestamp_monotonic(void)
{
	struct cli_capture_timestamp t1;
	struct cli_capture_timestamp t2;

	cli_capture_timestamp_now(&t1);
	cli_capture_timestamp_now(&t2);
	expect_true("ts_iso_len", strlen(t1.ts) == 24 && t1.ts[23] == 'Z',
		    "ISO-8601 UTC millisecond format expected");
	expect_true("ts_epoch_positive", t1.epoch_ms > 0,
		    "epoch_ms should be non-zero");
	expect_true("ts_mono_nondecreasing", t2.mono_us >= t1.mono_us,
		    "monotonic microseconds should be non-decreasing");
	expect_true("ts_mono_ms_match", t1.mono_ms == t1.mono_us / 1000ULL,
		    "mono_ms should match mono_us / 1000");
}

static void test_jsonl_formatting(void)
{
	struct cli_capture_timestamp stamp;
	struct cli_capture_done_event_info done_info;
	char *line;

	memset(&stamp, 0, sizeof(stamp));
	snprintf(stamp.ts, sizeof(stamp.ts), "2026-11-28T21:10:00.123Z");
	stamp.epoch_ms = 1795900200123ULL;
	stamp.mono_ms = 42001ULL;
	stamp.mono_us = 42001456ULL;

	line = cli_capture_format_armed_json(&stamp, 50000000ULL, 3,
					     "C:\\logs\\cap.dsl");
	expect_true("armed_nonnull", line != NULL, "armed json should format");
	expect_true("armed_single_line", strchr(line, '\n') == NULL,
		    "armed json must be single line");
	expect_true("armed_event", strstr(line, "\"event\":\"armed\"") != NULL,
		    "missing armed event");
	expect_true("armed_mono", strstr(line, "\"mono_us\":42001456") != NULL,
		    "missing mono_us");
	expect_true("armed_file_escaped",
		    strstr(line, "\"file\":\"C:\\\\logs\\\\cap.dsl\"") != NULL,
		    "file path should be JSON-escaped");
	g_free(line);

	line = cli_capture_format_started_json(&stamp, 50000000ULL, 3);
	expect_true("started_event",
		    line && strstr(line, "\"event\":\"sampling-started\"") != NULL,
		    "missing sampling-started event");
	expect_true("started_ts",
		    line && strstr(line, "\"ts\":\"2026-11-28T21:10:00.123Z\"") != NULL,
		    "missing ts");
	g_free(line);

	line = cli_capture_format_status_json(&stamp, CLI_CAPTURE_STATE_SAMPLING,
					      12345678ULL, 50000000ULL, 246ULL);
	expect_true("status_event",
		    line && strstr(line, "\"event\":\"status\"") != NULL,
		    "missing status event");
	expect_true("status_state",
		    line && strstr(line, "\"state\":\"sampling\"") != NULL,
		    "missing sampling state");
	expect_true("status_samples",
		    line && strstr(line, "\"samples\":12345678") != NULL,
		    "missing samples");
	g_free(line);

	memset(&done_info, 0, sizeof(done_info));
	done_info.success = TRUE;
	done_info.stop_reason = "user_stop";
	done_info.samples = 149225472ULL;
	done_info.samplerate = 50000000ULL;
	done_info.duration_ms = 2984ULL;
	done_info.file = "C:\\logs\\cap.dsl";
	done_info.file_written = TRUE;
	done_info.complete = TRUE;
	line = cli_capture_format_done_json(&stamp, &done_info);
	expect_true("done_event",
		    line && strstr(line, "\"event\":\"done\"") != NULL,
		    "missing done event");
	expect_true("done_reason",
		    line && strstr(line, "\"stop_reason\":\"user_stop\"") != NULL,
		    "missing stop_reason");
	expect_true("done_complete",
		    line && strstr(line, "\"file_written\":true,\"complete\":true") != NULL,
		    "missing file_written/complete");
	expect_true("done_no_error",
		    line && strstr(line, "\"error\"") == NULL,
		    "successful done must not include error field");
	g_free(line);

	done_info.success = FALSE;
	done_info.stop_reason = "device_limit";
	done_info.file_written = TRUE;
	done_info.complete = FALSE;
	done_info.error_text = "device buffer overflow";
	line = cli_capture_format_done_json(&stamp, &done_info);
	expect_true("done_partial_flags",
		    line && strstr(line, "\"file_written\":true,\"complete\":false") != NULL,
		    "device_limit with saved file should set file_written=true complete=false");
	expect_true("done_error_text",
		    line && strstr(line, "\"error\":\"device buffer overflow\"") != NULL,
		    "error text should be included on failure");
	g_free(line);
}

int main(void)
{
	test_stdin_command_parsing();
	test_state_names();
	test_timestamp_monotonic();
	test_jsonl_formatting();
	printf("capture_events_test: PASS\n");
	return 0;
}
