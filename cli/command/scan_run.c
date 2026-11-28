#include <stdio.h>

#include "command_internal.h"
#include "parse.h"
#include "command_result.h"
#include "device_config.h"
#include "device_selected.h"

int scan_run(const struct cli_command_shape *shape)
{
	struct ds_device_scan_info *list = NULL;
	int count = 0;
	char wanted_driver[64];
	char wanted_conn[64];
	char spec_serial[64];
	const char *wanted_serial;
	const char *json_file = shape ? shape->json_file : NULL;
	GPtrArray *entries;
	gboolean first = TRUE;

	cli_command_parse_driver_spec_ex(shape ? shape->driver_spec : NULL,
					 wanted_driver, sizeof(wanted_driver),
					 wanted_conn, sizeof(wanted_conn),
					 spec_serial, sizeof(spec_serial));
	wanted_serial = (shape && shape->serial && *shape->serial) ?
		shape->serial : spec_serial;

	if (cli_device_selected_ensure_sigrok() != SR_OK) {
		cli_support_command_result_write_error_json(json_file, "scan",
					 "ds_lib_init failed");
		return 1;
	}

	ds_reload_device_list();
	g_usleep(200000);
	ds_get_device_scan_list(&list, &count);

	entries = cli_support_command_result_scan_entries_new();
	for (int i = 0; i < count; i++) {
		const char *driver = list[i].driver_name[0] ? list[i].driver_name : NULL;
		const char *serial = list[i].serial[0] ? list[i].serial : NULL;
		const char *usb_path = list[i].usb_path[0] ? list[i].usb_path : NULL;
		const char *conn = list[i].conn[0] ? list[i].conn : NULL;
		char *driver_spec = NULL;

		if (wanted_driver[0]) {
			if (!driver || g_ascii_strcasecmp(driver, wanted_driver) != 0)
				continue;
		}
		if (wanted_serial[0]) {
			gboolean match = (serial && g_ascii_strcasecmp(serial, wanted_serial) == 0) ||
					 (usb_path && g_ascii_strcasecmp(usb_path, wanted_serial) == 0);
			if (!match)
				continue;
		}
		if (wanted_conn[0]) {
			gboolean match = (conn && g_ascii_strcasecmp(conn, wanted_conn) == 0) ||
					 (usb_path && g_ascii_strcasecmp(usb_path, wanted_conn) == 0) ||
					 (serial && g_ascii_strcasecmp(serial, wanted_conn) == 0);
			if (!match)
				continue;
		}

		first = FALSE;
		if (driver && serial)
			driver_spec = g_strdup_printf("%s:serial=%s", driver, serial);
		else if (driver)
			driver_spec = g_strdup(driver);

		cli_support_command_result_scan_entries_add_ex(
			entries, i, (uint64_t)list[i].handle, list[i].name,
			driver, driver_spec, serial, usb_path, conn);
		g_free(driver_spec);

		if (driver && serial && conn) {
			printf("%d: %s [%s] serial=%s conn=%s\n",
			       i, list[i].name, driver, serial, conn);
		} else if (driver && serial) {
			printf("%d: %s [%s] serial=%s\n",
			       i, list[i].name, driver, serial);
		} else if (driver) {
			printf("%d: %s [%s]\n", i, list[i].name, driver);
		} else {
			printf("%d: %s [driver unresolved]\n", i, list[i].name);
		}
	}

	if (first)
		printf("No devices found.\n");

	cli_support_command_result_write_scan_json(json_file, entries);
	g_ptr_array_free(entries, TRUE);
	g_free(list);
	ds_lib_exit();
	return 0;
}
