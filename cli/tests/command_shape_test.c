#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shape.h"
#include "option_state.h"
#include "path_normalize.h"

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
		fprintf(stderr,
			"[FAIL] %s: expected \"%s\", got \"%s\"\n",
			name, expected ? expected : "(null)",
			actual ? actual : "(null)");
		exit(1);
	}
}

static gchar **dup_strv(const char *first, const char *second)
{
	gchar **items = g_new0(gchar *, second ? 3 : 2);

	items[0] = g_strdup(first);
	if (second)
		items[1] = g_strdup(second);
	return items;
}

static void test_selector_conflict(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.scan_devs = TRUE;
	opts.show = TRUE;

	expect_true("selector_conflict",
		    cli_command_shape_build(&shape, &opts) != 0,
		    "shape build should fail");
	expect_text("selector_conflict",
		    "top-level command selectors cannot be combined",
		    cli_command_shape_error_text(&shape));

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_capture_normalization(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.drv = g_strdup("virtual-demo");
	opts.output_file = g_strdup("capture.sr");
	opts.samples = g_strdup("1000");

	expect_true("capture_normalization",
		    cli_command_shape_build(&shape, &opts) == 0,
		    "shape build should succeed");
	expect_true("capture_normalization",
		    shape.kind == CLI_COMMAND_LIVE_CAPTURE,
		    "expected live capture");
	expect_text("capture_normalization", "capture", shape.command_name);
	expect_text("capture_normalization", "srzip", shape.output_format_id);
	expect_true("capture_normalization", !shape.use_dsl_output,
		    "capture should default to srzip output");
	expect_true("capture_normalization", shape.has_samples,
		    "capture should normalize --samples");
	expect_true("capture_normalization", shape.sample_limit == 1000ULL,
		    "capture sample limit mismatch");

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_offline_export_dsl(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.input_file = g_strdup("fixture.sr");
	opts.output_file = g_strdup("fixture.dsl");
	opts.output_format = g_strdup("dsl");

	expect_true("offline_export_dsl",
		    cli_command_shape_build(&shape, &opts) == 0,
		    "shape build should succeed");
	expect_true("offline_export_dsl",
		    shape.kind == CLI_COMMAND_OFFLINE_EXPORT,
		    "expected offline export");
	expect_text("offline_export_dsl", "export", shape.command_name);
	expect_true("offline_export_dsl", shape.use_dsl_output,
		    "dsl output flag should be set");
	expect_text("offline_export_dsl", "dsl", shape.output_format_id);

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_live_decode_output_mismatch(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.drv = g_strdup("virtual-demo");
	opts.pd_stacks = dup_strv("uart", NULL);
	opts.decode_outputs = dup_strv("uart-a.csv", "uart-b.csv");

	expect_true("live_decode_output_mismatch",
		    cli_command_shape_build(&shape, &opts) != 0,
		    "shape build should fail");
	expect_text("live_decode_output_mismatch",
		    "live protocol decode requires one --decode-output for each -P",
		    cli_command_shape_error_text(&shape));

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_live_decode_rejects_waveform_output(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.drv = g_strdup("virtual-demo");
	opts.pd_stacks = dup_strv("uart", NULL);
	opts.decode_outputs = dup_strv("uart.csv", NULL);
	opts.output_file = g_strdup("capture.dsl");

	expect_true("live_decode_rejects_waveform_output",
		    cli_command_shape_build(&shape, &opts) != 0,
		    "shape build should fail");
	expect_text("live_decode_rejects_waveform_output",
		    "live protocol decode mode cannot be mixed with capture output options",
		    cli_command_shape_error_text(&shape));

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_path_normalization_windows(void)
{
	char *norm = NULL;
	const char *err = NULL;

	expect_true("msys_drive_lower",
		    cli_support_path_normalize_for_platform(
			    "/c/Users/test/out.dsl", TRUE, &norm, &err) == 0,
		    "MSYS drive path should normalize");
	expect_text("msys_drive_lower", "C:/Users/test/out.dsl", norm);
	g_free(norm);

	expect_true("msys_drive_upper",
		    cli_support_path_normalize_for_platform(
			    "/D/logs/a.sr", TRUE, &norm, &err) == 0,
		    "MSYS uppercase drive path should normalize");
	expect_text("msys_drive_upper", "D:/logs/a.sr", norm);
	g_free(norm);

	expect_true("windows_path_passthrough",
		    cli_support_path_normalize_for_platform(
			    "C:\\Users\\test\\out.dsl", TRUE, &norm, &err) == 0,
		    "Windows path should pass through");
	expect_text("windows_path_passthrough", "C:\\Users\\test\\out.dsl", norm);
	g_free(norm);

	expect_true("unc_path_passthrough",
		    cli_support_path_normalize_for_platform(
			    "//server/share/out.dsl", TRUE, &norm, &err) == 0,
		    "UNC path should pass through");
	expect_text("unc_path_passthrough", "//server/share/out.dsl", norm);
	g_free(norm);

	expect_true("unsupported_posix_on_windows",
		    cli_support_path_normalize_for_platform(
			    "/tmp/out.dsl", TRUE, &norm, &err) != 0,
		    "POSIX /tmp path on Windows should fail explicitly");
	expect_true("unsupported_posix_on_windows_msg",
		    err && strstr(err, "POSIX") != NULL,
		    "error message should mention POSIX path");

	expect_true("posix_on_linux",
		    cli_support_path_normalize_for_platform(
			    "/tmp/out.dsl", FALSE, &norm, &err) == 0,
		    "POSIX path on non-Windows should pass through");
	expect_text("posix_on_linux", "/tmp/out.dsl", norm);
	g_free(norm);
}

static void test_show_and_get_accept_channel_and_serial(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.show = TRUE;
	opts.drv = g_strdup("DSLogic");
	opts.serial = g_strdup("usb:2-5.4");
	opts.configs = dup_strv("samplerate=50M", NULL);
	opts.channels = g_strdup("0,1");

	expect_true("show_with_config_channels",
		    cli_command_shape_build(&shape, &opts) == 0,
		    "show should allow -c, -C, and --serial");
	expect_text("show_serial", "usb:2-5.4", shape.serial);

	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

static void test_json_events_option_rules(void)
{
	struct cli_option_state opts;
	struct cli_command_shape shape;

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.drv = g_strdup("virtual-demo");
	opts.output_file = g_strdup("cap.dsl");
	opts.output_format = g_strdup("dsl");
	opts.json_events = TRUE;

	expect_true("json_events_live_capture",
		    cli_command_shape_build(&shape, &opts) == 0,
		    "live capture should accept --json-events");
	expect_true("json_events_flag", shape.json_events,
		    "shape.json_events should be true");
	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);

	cli_command_option_state_init(&opts);
	cli_command_shape_init(&shape);
	opts.scan_devs = TRUE;
	opts.json_events = TRUE;
	expect_true("json_events_rejected_on_scan",
		    cli_command_shape_build(&shape, &opts) != 0,
		    "scan should reject --json-events");
	cli_command_shape_clear(&shape);
	cli_command_option_state_clear(&opts);
}

int main(void)
{
	test_selector_conflict();
	test_capture_normalization();
	test_offline_export_dsl();
	test_live_decode_output_mismatch();
	test_live_decode_rejects_waveform_output();
	test_path_normalization_windows();
	test_show_and_get_accept_channel_and_serial();
	test_json_events_option_rules();
	printf("command_shape_test: PASS\n");
	return 0;
}
