#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>

#include "libsigrok4DSL/libsigrok.h"
#include "libsigrok4DSL/libsigrok-internal.h"

static GMutex test_mutex;
static GCond test_cond;
static int g_end_event_received = 0;
static int g_end_event_code = 0;
static int g_callback_in_flight = 0;
static int g_callback_delay_ms = 0;
static uint64_t g_data_packets = 0;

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

static void reset_test_state(int delay_ms)
{
	g_mutex_lock(&test_mutex);
	g_end_event_received = 0;
	g_end_event_code = 0;
	g_callback_in_flight = 0;
	g_callback_delay_ms = delay_ms;
	g_data_packets = 0;
	g_mutex_unlock(&test_mutex);
}

static void test_event_cb(int event)
{
	int delay_ms = 0;

	g_mutex_lock(&test_mutex);
	g_callback_in_flight++;
	delay_ms = g_callback_delay_ms;
	g_mutex_unlock(&test_mutex);

	if ((event == DS_EV_COLLECT_TASK_END ||
	     event == DS_EV_COLLECT_TASK_END_BY_ERROR ||
	     event == DS_EV_COLLECT_TASK_END_BY_DETACHED) &&
	    delay_ms > 0) {
		g_usleep((gulong)delay_ms * 1000UL);
	}

	g_mutex_lock(&test_mutex);
	if (event == DS_EV_COLLECT_TASK_END ||
	    event == DS_EV_COLLECT_TASK_END_BY_ERROR ||
	    event == DS_EV_COLLECT_TASK_END_BY_DETACHED) {
		g_end_event_received++;
		g_end_event_code = event;
	}
	g_callback_in_flight--;
	g_cond_broadcast(&test_cond);
	g_mutex_unlock(&test_mutex);
}

static void test_data_cb(const struct sr_dev_inst *sdi,
			 const struct sr_datafeed_packet *packet)
{
	(void)sdi;
	if (!packet)
		return;
	if (packet->type == SR_DF_LOGIC) {
		g_mutex_lock(&test_mutex);
		g_data_packets++;
		g_cond_broadcast(&test_cond);
		g_mutex_unlock(&test_mutex);
	}
}

static int activate_demo_device(struct ds_device_full_info *info_out)
{
	struct ds_device_scan_info *list = NULL;
	int count = 0;
	ds_device_handle demo_handle = NULL_HANDLE;

	if (ds_get_device_scan_list(&list, &count) != SR_OK)
		return -1;
	for (int i = 0; i < count; i++) {
		if (strcmp(list[i].driver_name, "virtual-demo") == 0) {
			demo_handle = list[i].handle;
			break;
		}
	}
	g_free(list);
	if (demo_handle == NULL_HANDLE)
		return -1;
	if (ds_active_device(demo_handle) != SR_OK)
		return -1;
	if (info_out && ds_get_actived_device_info(info_out) != SR_OK)
		return -1;
	return 0;
}

static void test_natural_end_quiescence(void)
{
	GVariant *v_rate = g_variant_new_uint64(1000000ULL);
	GVariant *v_lim = g_variant_new_uint64(16384ULL);

	reset_test_state(80);
	expect_true("natural_end",
		    ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE, v_rate) == SR_OK,
		    "set samplerate failed");
	expect_true("natural_end",
		    ds_set_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES, v_lim) == SR_OK,
		    "set limit_samples failed");

	expect_true("natural_end", ds_start_collect() == SR_OK, "ds_start_collect failed");
	expect_true("natural_end", ds_wait_collect(5000) == SR_OK,
		    "ds_wait_collect should succeed on natural end");

	g_mutex_lock(&test_mutex);
	expect_true("natural_end", g_callback_in_flight == 0,
		    "callback must be quiescent after ds_wait_collect");
	expect_true("natural_end", g_end_event_received == 1 &&
		    g_end_event_code == DS_EV_COLLECT_TASK_END,
		    "expected DS_EV_COLLECT_TASK_END before wait returns");
	expect_true("natural_end", g_data_packets > 0, "expected logic data packets");
	g_mutex_unlock(&test_mutex);

	expect_true("natural_end", ds_is_collecting() == 0,
		    "ds_is_collecting should be 0 after wait");
	{
		struct ds_collect_stats stats;
		memset(&stats, 0, sizeof(stats));
		expect_true("natural_end", ds_get_collect_stats(&stats) == SR_OK,
			    "ds_get_collect_stats failed");
		expect_true("natural_end",
			    stats.device_rx_bytes > 0 &&
			    stats.device_rx_bytes == stats.device_forwarded_bytes &&
			    stats.device_dropped_bytes == 0,
			    "collect byte stats mismatch on natural end");
	}
}

static void test_user_stop_quiescence(void)
{
	GVariant *v_rate = g_variant_new_uint64(1000000ULL);
	GVariant *v_lim = g_variant_new_uint64(50000000ULL);
	gint64 t0;
	gint64 t1;

	reset_test_state(60);
	expect_true("user_stop",
		    ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE, v_rate) == SR_OK,
		    "set samplerate failed");
	expect_true("user_stop",
		    ds_set_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES, v_lim) == SR_OK,
		    "set limit_samples failed");

	expect_true("user_stop", ds_start_collect() == SR_OK, "ds_start_collect failed");
	g_mutex_lock(&test_mutex);
	while (g_data_packets == 0) {
		gint64 deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
		if (!g_cond_wait_until(&test_cond, &test_mutex, deadline))
			break;
	}
	g_mutex_unlock(&test_mutex);

	t0 = g_get_monotonic_time();
	expect_true("user_stop", ds_request_stop_collect() == SR_OK,
		    "ds_request_stop_collect should succeed");
	t1 = g_get_monotonic_time();
	expect_true("user_stop", (t1 - t0) < 50 * G_TIME_SPAN_MILLISECOND,
		    "ds_request_stop_collect should be non-blocking");

	expect_true("user_stop", ds_wait_collect(5000) == SR_OK,
		    "ds_wait_collect should succeed after request stop");

	g_mutex_lock(&test_mutex);
	expect_true("user_stop", g_callback_in_flight == 0,
		    "callback must be quiescent after stop wait");
	expect_true("user_stop", g_end_event_received == 1,
		    "expected terminal event before wait returns");
	g_mutex_unlock(&test_mutex);
}

static int failing_acq_start(struct sr_dev_inst *sdi, void *cb_data)
{
	(void)sdi;
	(void)cb_data;
	return SR_ERR;
}

static void test_error_exit_quiescence(struct sr_dev_inst *sdi)
{
	struct sr_dev_driver *orig_driver = sdi->driver;
	struct sr_dev_driver fail_driver = *orig_driver;

	fail_driver.dev_acquisition_start = failing_acq_start;
	sdi->driver = &fail_driver;

	reset_test_state(50);
	expect_true("error_exit", ds_start_collect() == SR_OK, "ds_start_collect failed");
	expect_true("error_exit", ds_wait_collect(5000) == SR_OK,
		    "ds_wait_collect should succeed after error exit");

	g_mutex_lock(&test_mutex);
	expect_true("error_exit", g_callback_in_flight == 0,
		    "callback must be quiescent after error wait");
	expect_true("error_exit", g_end_event_received == 1 &&
		    g_end_event_code == DS_EV_COLLECT_TASK_END_BY_ERROR,
		    "expected DS_EV_COLLECT_TASK_END_BY_ERROR");
	g_mutex_unlock(&test_mutex);

	sdi->driver = orig_driver;
}

static volatile int g_release_hung_start = 0;
static volatile int g_force_stop_invoked = 0;

static int hung_acq_start(struct sr_dev_inst *sdi, void *cb_data)
{
	(void)sdi;
	(void)cb_data;
	while (!g_atomic_int_get(&g_release_hung_start))
		g_usleep(10000);
	return SR_ERR;
}

static int hung_acq_force_stop(const struct sr_dev_inst *sdi, void *cb_data)
{
	(void)sdi;
	(void)cb_data;
	g_atomic_int_set(&g_force_stop_invoked, 1);
	g_atomic_int_set(&g_release_hung_start, 1);
	return SR_OK;
}

static void test_wait_timeout_interruptible(struct sr_dev_inst *sdi)
{
	struct sr_dev_driver *orig_driver = sdi->driver;
	struct sr_dev_driver hung_driver = *orig_driver;
	gint64 t0;
	gint64 elapsed_ms;
	int wait_rc;

	g_atomic_int_set(&g_release_hung_start, 0);
	g_atomic_int_set(&g_force_stop_invoked, 0);
	hung_driver.dev_acquisition_start = hung_acq_start;
	hung_driver.dev_acquisition_force_stop = hung_acq_force_stop;
	sdi->driver = &hung_driver;

	reset_test_state(0);
	expect_true("wait_timeout", ds_start_collect() == SR_OK, "ds_start_collect failed");
	expect_true("wait_timeout", ds_request_stop_collect() == SR_OK,
		    "ds_request_stop_collect failed");

	t0 = g_get_monotonic_time();
	wait_rc = ds_wait_collect(120);
	elapsed_ms = (g_get_monotonic_time() - t0) / G_TIME_SPAN_MILLISECOND;
	expect_true("wait_timeout", wait_rc == SR_ERR_TIMEOUT,
		    "ds_wait_collect must return SR_ERR_TIMEOUT when blocked");
	expect_true("wait_timeout", elapsed_ms >= 80 && elapsed_ms < 2000,
		    "ds_wait_collect timeout duration out of range");

	expect_true("wait_timeout", ds_force_stop_collect() == SR_OK,
		    "ds_force_stop_collect should succeed");
	expect_true("wait_timeout", g_atomic_int_get(&g_force_stop_invoked) == 1,
		    "force stop hook should be invoked");
	expect_true("wait_timeout", ds_wait_collect(5000) == SR_OK,
		    "subsequent ds_wait_collect must succeed once force stopped");
	sdi->driver = orig_driver;
}

int main(void)
{
	struct ds_device_full_info info;

	ds_set_event_callback(test_event_cb);
	ds_set_datafeed_callback(test_data_cb);
	expect_true("init", ds_lib_init() == SR_OK, "ds_lib_init failed");
	memset(&info, 0, sizeof(info));
	expect_true("init", activate_demo_device(&info) == 0 && info.di != NULL,
		    "activate virtual-demo failed");

	test_natural_end_quiescence();
	test_user_stop_quiescence();
	test_error_exit_quiescence(info.di);
	test_wait_timeout_interruptible(info.di);

	ds_lib_exit();
	printf("collect_lifecycle_test: PASS\n");
	return 0;
}
