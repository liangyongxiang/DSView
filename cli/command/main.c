#include <stdio.h>
#include <signal.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "command_internal.h"
#include "config.h"
#include "json.h"
#include "waveform_session.h"

static volatile sig_atomic_t g_user_stop_requested = 0;

static void on_stop_signal(int sig)
{
	(void)sig;
	g_user_stop_requested = 1;
}

void cli_command_request_user_stop(void)
{
	g_user_stop_requested = 1;
	cli_waveform_session_wake_user_stop();
}

int cli_command_user_stop_requested(void)
{
	return g_user_stop_requested != 0;
}

#ifdef _WIN32
static BOOL WINAPI on_console_ctrl(DWORD ctrl_type)
{
	if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
	    ctrl_type == CTRL_CLOSE_EVENT) {
		cli_command_request_user_stop();
		return TRUE;
	}
	return FALSE;
}
#endif

int main(int argc, char **argv)
{
	struct cli_option_state opts_storage;
	const struct cli_option_state *opts = &opts_storage;
	struct cli_command_shape command_shape_storage;
	const struct cli_command_shape *shape = &command_shape_storage;
	int rc = 1;

	signal(SIGTERM, on_stop_signal);
	signal(SIGINT, on_stop_signal);
#ifdef _WIN32
	signal(SIGBREAK, on_stop_signal);
	SetConsoleCtrlHandler(on_console_ctrl, TRUE);
#endif

	cli_command_option_state_init(&opts_storage);
	cli_command_shape_init(&command_shape_storage);

	if (cli_command_options_parse(&opts_storage, argc, argv) != 0) {
		cli_command_options_show_help(opts);
		goto done;
	}

	if (opts->help) {
		cli_command_options_show_help(opts);
		rc = 0;
		goto done;
	}

	if (opts->version) {
		printf("dsview-cli %s\n", DS_VERSION_STRING);
		rc = 0;
		goto done;
	}

	if (cli_command_shape_build(&command_shape_storage, opts) != 0) {
		fprintf(stderr, "%s\n", cli_command_shape_error_text(shape));
		cli_support_json_write_envelope(shape->owned_json_file,
					shape->command_name ? shape->command_name :
					"command",
					FALSE, NULL,
					cli_command_shape_error_text(shape));
		goto done;
	}

	switch (shape->kind) {
	case CLI_COMMAND_SCAN:
		rc = scan_run(shape);
		break;
	case CLI_COMMAND_SHOW:
		rc = show_run(shape);
		break;
	case CLI_COMMAND_GET:
		rc = get_run(shape);
		break;
	case CLI_COMMAND_SET:
		rc = set_run(shape);
		break;
	case CLI_COMMAND_OFFLINE_DECODE:
		rc = decode_run(shape);
		break;
	case CLI_COMMAND_OFFLINE_EXPORT:
		rc = export_run(shape);
		break;
	case CLI_COMMAND_LIVE_CAPTURE:
	case CLI_COMMAND_LIVE_DECODE:
		rc = capture_run(shape);
		break;
	case CLI_COMMAND_NONE:
	default:
		break;
	}

done:
	cli_command_shape_clear(&command_shape_storage);
	cli_command_options_free(&opts_storage);
	return rc;
}
