#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_selected.h"
#include "command_result.h"
#include "json.h"

int ds_lib_init(void) { return SR_OK; }
int ds_lib_exit(void) { return SR_OK; }
void ds_set_firmware_resource_dir(const char *dir) { (void)dir; }
void ds_set_user_data_dir(const char *dir) { (void)dir; }
void ds_set_event_callback(dslib_event_callback_t cb) { (void)cb; }
void ds_set_datafeed_callback(ds_datafeed_callback_t cb) { (void)cb; }
void ds_log_level(int level) { (void)level; }
int ds_reload_device_list(void) { return SR_OK; }
int ds_get_device_list(struct ds_device_base_info **out, int *cnt) { (void)out; (void)cnt; return SR_OK; }
int ds_get_device_scan_list(struct ds_device_scan_info **out, int *cnt) { (void)out; (void)cnt; return SR_OK; }
int ds_active_device(ds_device_handle handle) { (void)handle; return SR_OK; }
int ds_active_device_by_index(int index) { (void)index; return SR_OK; }
int ds_get_actived_device_info(struct ds_device_full_info *info) { (void)info; return SR_OK; }
int ds_get_actived_device_init_status(int *status) { if (status) *status = 1; return SR_OK; }
int ds_get_actived_device_mode(void) { return LOGIC; }
int ds_get_last_error(void) { return SR_OK; }
int ds_release_actived_device(void) { return SR_OK; }
int ds_remove_device(ds_device_handle handle) { (void)handle; return SR_OK; }
int ds_device_from_file(const char *file_path) { (void)file_path; return SR_OK; }
void cli_waveform_session_event_callback(int event) { (void)event; }
void cli_waveform_session_datafeed_callback(const struct sr_dev_inst *sdi,
					    const struct sr_datafeed_packet *packet)
{
	(void)sdi;
	(void)packet;
}

static void expect_true(const char *name, int cond, const char *msg)
{
	if (!cond) {
		fprintf(stderr, "[FAIL] %s: %s\n", name, msg);
		exit(1);
	}
}

static void test_multi_device_selection(void)
{
	struct ds_device_scan_info list[4];
	const char *err = NULL;

	memset(list, 0, sizeof(list));

	list[0].handle = 1;
	snprintf(list[0].name, sizeof(list[0].name), "Demo Device");
	snprintf(list[0].driver_name, sizeof(list[0].driver_name), "virtual-demo");
	list[0].dev_type = DEV_TYPE_DEMO;

	list[1].handle = 2;
	snprintf(list[1].name, sizeof(list[1].name), "DSLogic U3Pro16");
	snprintf(list[1].driver_name, sizeof(list[1].driver_name), "DSLogic");
	snprintf(list[1].serial, sizeof(list[1].serial), "SN-AAA111");
	snprintf(list[1].usb_path, sizeof(list[1].usb_path), "2-5.4");
	snprintf(list[1].conn, sizeof(list[1].conn), "2.7");
	list[1].dev_type = DEV_TYPE_USB;

	list[2].handle = 3;
	snprintf(list[2].name, sizeof(list[2].name), "DSLogic U3Pro16");
	snprintf(list[2].driver_name, sizeof(list[2].driver_name), "DSLogic");
	snprintf(list[2].serial, sizeof(list[2].serial), "SN-BBB222");
	snprintf(list[2].usb_path, sizeof(list[2].usb_path), "2-5.5");
	snprintf(list[2].conn, sizeof(list[2].conn), "2.8");
	list[2].dev_type = DEV_TYPE_USB;

	list[3].handle = 4;
	snprintf(list[3].name, sizeof(list[3].name), "DSLogic U3Pro16");
	snprintf(list[3].driver_name, sizeof(list[3].driver_name), "DSLogic");
	snprintf(list[3].serial, sizeof(list[3].serial), "usb-2-6.1");
	snprintf(list[3].usb_path, sizeof(list[3].usb_path), "2-6.1");
	snprintf(list[3].conn, sizeof(list[3].conn), "2.9");
	list[3].dev_type = DEV_TYPE_USB;

	expect_true("select_by_serial_flag",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic", "SN-BBB222", &err) == 2,
		    "should pick second DSLogic by --serial");
	expect_true("select_by_driver_serial_spec",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic:serial=SN-AAA111", NULL, &err) == 1,
		    "should pick first DSLogic by driver:serial=");
	expect_true("select_by_usb_path_serial",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic:serial=usb-2-6.1", NULL, &err) == 3,
		    "should pick third DSLogic by usb- path driver_spec");
	expect_true("select_by_bare_usb_path",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic", "2-5.5", &err) == 2,
		    "should match usb_path via --serial");
	expect_true("select_by_conn_bus_addr",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic:conn=2.8", NULL, &err) == 2,
		    "should pick by conn=bus.addr");
	expect_true("serial_flag_overrides_spec",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic:serial=SN-AAA111", "SN-BBB222", &err) == 2,
		    "--serial should override spec serial");
	expect_true("serial_only_without_driver",
		    cli_device_selected_match_scan_list(list, 4, NULL, "SN-BBB222", &err) == 2,
		    "should match by --serial even without -d");
	expect_true("missing_serial_fails",
		    cli_device_selected_match_scan_list(list, 4, "DSLogic", "SN-MISSING", &err) == -1,
		    "unknown serial should fail");
	expect_true("wrong_driver_with_valid_serial_fails",
		    cli_device_selected_match_scan_list(list, 4, "virtual-demo", "SN-AAA111", &err) == -1,
		    "mismatched driver + serial should fail");
}

static void test_capture_result_json_envelope(void)
{
	struct cli_capture_result res;
	gchar *tmp_dir = g_dir_make_tmp("dsview-cli-json-XXXXXX", NULL);
	gchar *json_path;
	gchar *contents = NULL;

	expect_true("tmp_dir", tmp_dir != NULL, "failed to create temp dir");
	json_path = g_build_filename(tmp_dir, "out.json", NULL);

	memset(&res, 0, sizeof(res));
	res.mode = "logic";
	res.output_format = "dsl";
	res.samples = 123456ULL;
	res.samplerate = 50000000ULL;
	res.unitsize = 1;
	res.file = "C:/logs/test.dsl";
	res.stop_reason = "device_limit";
	res.duration_ms = 2;
	res.started_at = "2026-11-29T00:00:00.123Z";
	res.started_at_ms = 1795824000123ULL;

	expect_true("write_json",
		    cli_support_command_result_write_capture_result_json(
			    json_path, FALSE, &res, "device buffer overflow") == 0,
		    "failed to write failure result json");
	expect_true("read_json",
		    g_file_get_contents(json_path, &contents, NULL, NULL),
		    "failed to read json file");
	expect_true("json_has_success_false",
		    strstr(contents, "\"success\":false") != NULL,
		    "missing success:false");
	expect_true("json_has_stop_reason",
		    strstr(contents, "\"stop_reason\":\"device_limit\"") != NULL,
		    "missing stop_reason");
	expect_true("json_has_samples",
		    strstr(contents, "\"samples\":123456") != NULL,
		    "missing samples");
	expect_true("json_has_error",
		    strstr(contents, "\"error\":\"device buffer overflow\"") != NULL,
		    "missing error");

	g_free(contents);
	remove(json_path);
	g_rmdir(tmp_dir);
	g_free(json_path);
	g_free(tmp_dir);
}

int main(void)
{
	test_multi_device_selection();
	test_capture_result_json_envelope();
	printf("device_selected_test: PASS\n");
	return 0;
}
