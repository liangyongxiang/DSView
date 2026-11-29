/*
 * waveform_session.c - shared waveform session execution for dsview-cli.
 */

#include "channel_selection_state.h"
#include "command_internal.h"
#include "command_result.h"
#include "path_normalize.h"
#include "shape.h"
#include "runtime.h"
#include "device_config.h"
#include "logic_source.h"
#include "device_selected.h"
#include "srzip_session_conversion.h"
#include "session_timeout.h"
#include "capture_events.h"
#include "waveform_archive_output.h"
#include "waveform_session.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

struct capture_runtime_state {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	volatile int done;
	volatile int error;
	volatile int overflow;
	volatile int sampling_started;
	volatile int archive_write_error;
	enum cli_waveform_source_kind source_kind;
	enum cli_capture_lifecycle_state state;
	gboolean json_events;
	uint64_t samplerate;
	const char *output_file;
	uint64_t sample_bytes;
	uint64_t received_cross_bytes;
	uint64_t received_split_bytes;
	int capped_by_limit;
	int unitsize;
	uint64_t limit_samples;
	int hw_nch;
	const struct channel_selection_state *channel_state;
	uint8_t cross_leftover[MAX_CH * 8];
	size_t cross_leftover_len;
	int active_slot[MAX_CH];
	int active_bit[MAX_CH];
	int active_count;
	uint8_t *batch_buf;
	size_t batch_buf_cap;
	char started_at[40];
	uint64_t started_at_ms;
	uint64_t armed_mono_us;
	uint64_t started_mono_us;
};

struct capture_callback_bridge {
	struct capture_runtime_state *runtime;
	struct cli_waveform_archive *archive;
	struct decode_runtime *decode_runtime;
	enum cli_stream_mode stream_mode;
};

enum {
	PARALLEL_EMIT_BATCH_GROUPS = 1024,
	CLI_STOP_COLLECT_TIMEOUT_MS = 10000,
	CLI_HARD_CANCEL_WAIT_MS = 2000
};

static pthread_mutex_t capture_bridge_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stdout_emit_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct capture_callback_bridge capture_bridge = {
	.stream_mode = CLI_STREAM_CAPTURE,
};

static void emit_stdout_line(const char *line)
{
	if (!line)
		return;
	pthread_mutex_lock(&stdout_emit_mutex);
	fputs(line, stdout);
	fputc('\n', stdout);
	fflush(stdout);
	pthread_mutex_unlock(&stdout_emit_mutex);
}

const char *cli_waveform_session_stop_reason_name(
	enum cli_capture_stop_reason reason)
{
	switch (reason) {
	case CLI_STOP_REASON_USER_STOP:
		return "user_stop";
	case CLI_STOP_REASON_DURATION_REACHED:
		return "duration_reached";
	case CLI_STOP_REASON_DEVICE_LIMIT:
		return "device_limit";
	case CLI_STOP_REASON_STOP_TIMEOUT:
		return "stop_timeout";
	case CLI_STOP_REASON_ERROR:
		return "error";
	case CLI_STOP_REASON_NONE:
	default:
		return "error";
	}
}

enum cli_capture_stop_reason cli_waveform_session_classify_stop_reason(
	int session_error,
	int user_stop_requested,
	int device_overflow,
	uint64_t sample_count,
	uint64_t expected_samples)
{
	if (session_error)
		return CLI_STOP_REASON_ERROR;
	if (user_stop_requested)
		return CLI_STOP_REASON_USER_STOP;
	if (device_overflow)
		return CLI_STOP_REASON_DEVICE_LIMIT;
	if (cli_device_config_capture_is_truncated(sample_count,
						   expected_samples, 0))
		return CLI_STOP_REASON_DEVICE_LIMIT;
	return CLI_STOP_REASON_DURATION_REACHED;
}

static uint64_t samples_to_duration_ms(uint64_t sample_count,
				       uint64_t samplerate)
{
	if (!samplerate)
		return 0;
	return (sample_count / samplerate) * 1000ULL +
	       ((sample_count % samplerate) * 1000ULL) / samplerate;
}

static volatile int stdin_watcher_stop = 0;
static GThread *stdin_watcher_thread = NULL;

static void emit_status_snapshot(void)
{
	struct cli_capture_timestamp stamp;
	enum cli_capture_lifecycle_state state = CLI_CAPTURE_STATE_DONE;
	uint64_t samples = 0;
	uint64_t samplerate = 0;
	uint64_t duration_ms = 0;
	char *json_line;

	cli_capture_timestamp_now(&stamp);
	pthread_mutex_lock(&capture_bridge_mutex);
	if (capture_bridge.runtime) {
		struct capture_runtime_state *rt = capture_bridge.runtime;

		pthread_mutex_lock(&rt->mutex);
		state = rt->state;
		samplerate = rt->samplerate;
		samples = rt->unitsize > 0 ?
			rt->sample_bytes / (uint64_t)rt->unitsize : 0ULL;
		pthread_mutex_unlock(&rt->mutex);
	}
	pthread_mutex_unlock(&capture_bridge_mutex);

	duration_ms = samples_to_duration_ms(samples, samplerate);
	json_line = cli_capture_format_status_json(&stamp, state, samples,
						   samplerate, duration_ms);
	emit_stdout_line(json_line);
	g_free(json_line);
}

static void handle_stdin_line(const char *line)
{
	enum cli_stdin_control_cmd cmd = cli_capture_parse_stdin_command(line);

	if (cmd == CLI_STDIN_CMD_STATUS) {
		emit_status_snapshot();
	} else if (cmd == CLI_STDIN_CMD_STOP) {
		pthread_mutex_lock(&capture_bridge_mutex);
		if (capture_bridge.runtime) {
			struct capture_runtime_state *rt = capture_bridge.runtime;

			pthread_mutex_lock(&rt->mutex);
			if (rt->state == CLI_CAPTURE_STATE_ARMED ||
			    rt->state == CLI_CAPTURE_STATE_SAMPLING)
				rt->state = CLI_CAPTURE_STATE_STOPPING;
			pthread_mutex_unlock(&rt->mutex);
		}
		pthread_mutex_unlock(&capture_bridge_mutex);
		cli_command_request_user_stop();
	}
}

static gpointer stdin_stop_watcher_proc(gpointer data)
{
	char line[128];
	size_t len = 0;

	(void)data;

#ifdef _WIN32
	{
		HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
		DWORD ftype;

		if (h == NULL || h == INVALID_HANDLE_VALUE)
			return NULL;
		ftype = GetFileType(h);
		if (ftype != FILE_TYPE_PIPE && ftype != FILE_TYPE_CHAR &&
		    ftype != FILE_TYPE_DISK)
			return NULL;

		while (!g_atomic_int_get(&stdin_watcher_stop)) {
			if (ftype == FILE_TYPE_PIPE) {
				DWORD avail = 0;
				DWORD nread = 0;
				char ch = 0;

				if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
					break;
				if (avail == 0) {
					Sleep(20);
					continue;
				}
				if (!ReadFile(h, &ch, 1, &nread, NULL) || nread == 0)
					break;
				if (ch == '\n' || ch == '\r') {
					if (len > 0) {
						line[len] = '\0';
						handle_stdin_line(line);
						len = 0;
					}
				} else if (len + 1 < sizeof(line)) {
					line[len++] = ch;
				}
			} else if (ftype == FILE_TYPE_CHAR) {
				DWORD mode = 0;
				INPUT_RECORD rec;
				DWORD nread = 0;

				if (!GetConsoleMode(h, &mode)) {
					Sleep(20);
					continue;
				}
				if (WaitForSingleObject(h, 20) != WAIT_OBJECT_0)
					continue;
				if (!ReadConsoleInputA(h, &rec, 1, &nread) || nread == 0)
					break;
				if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
					char ch = rec.Event.KeyEvent.uChar.AsciiChar;

					if (ch == '\r' || ch == '\n') {
						if (len > 0) {
							line[len] = '\0';
							handle_stdin_line(line);
							len = 0;
						}
					} else if (ch >= 0x20 && len + 1 < sizeof(line)) {
						line[len++] = ch;
					}
				}
			} else {
				DWORD nread = 0;
				char ch = 0;

				if (!ReadFile(h, &ch, 1, &nread, NULL) || nread == 0)
					break;
				if (ch == '\n' || ch == '\r') {
					if (len > 0) {
						line[len] = '\0';
						handle_stdin_line(line);
						len = 0;
					}
				} else if (len + 1 < sizeof(line)) {
					line[len++] = ch;
				}
			}
		}
	}
#else
	while (!g_atomic_int_get(&stdin_watcher_stop)) {
		struct pollfd pfd;
		int prc;
		char ch = 0;
		ssize_t nread;

		pfd.fd = STDIN_FILENO;
		pfd.events = POLLIN;
		pfd.revents = 0;
		prc = poll(&pfd, 1, 20);
		if (prc < 0)
			break;
		if (prc == 0)
			continue;
		if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
			break;
		if (!(pfd.revents & POLLIN))
			continue;
		nread = read(STDIN_FILENO, &ch, 1);
		if (nread <= 0)
			break;
		if (ch == '\n' || ch == '\r') {
			if (len > 0) {
				line[len] = '\0';
				handle_stdin_line(line);
				len = 0;
			}
		} else if (len + 1 < sizeof(line)) {
			line[len++] = ch;
		}
	}
#endif
	if (len > 0 && !g_atomic_int_get(&stdin_watcher_stop)) {
		line[len] = '\0';
		handle_stdin_line(line);
	}
	return NULL;
}

static void start_stdin_stop_watcher(void)
{
	g_atomic_int_set(&stdin_watcher_stop, 0);
	stdin_watcher_thread = g_thread_new("stdin_stop",
					    stdin_stop_watcher_proc, NULL);
}

static void stop_stdin_stop_watcher(void)
{
	g_atomic_int_set(&stdin_watcher_stop, 1);
	if (stdin_watcher_thread) {
		g_thread_join(stdin_watcher_thread);
		stdin_watcher_thread = NULL;
	}
}

void cli_waveform_session_wake_user_stop(void)
{
	pthread_mutex_lock(&capture_bridge_mutex);
	if (capture_bridge.runtime) {
		pthread_mutex_lock(&capture_bridge.runtime->mutex);
		pthread_cond_signal(&capture_bridge.runtime->cond);
		pthread_mutex_unlock(&capture_bridge.runtime->mutex);
	}
	pthread_mutex_unlock(&capture_bridge_mutex);
}

static int write_command_error(const char *path, const char *command,
			       const char *error_text)
{
	cli_support_command_result_write_error_json(
		path, command, error_text ? error_text : "command failed");
	return 1;
}

static void emit_done_event_json(gboolean success,
				 const char *stop_reason,
				 uint64_t n_samples,
				 uint64_t samplerate,
				 uint64_t duration_ms,
				 const char *written_file,
				 gboolean file_written,
				 gboolean complete,
				 const char *error_text)
{
	struct cli_capture_timestamp stamp;
	struct cli_capture_done_event_info info;
	char *line;

	cli_capture_timestamp_now(&stamp);
	memset(&info, 0, sizeof(info));
	info.success = success;
	info.stop_reason = stop_reason ? stop_reason : "error";
	info.samples = n_samples;
	info.samplerate = samplerate;
	info.duration_ms = duration_ms;
	info.file = written_file ? written_file : "";
	info.file_written = file_written;
	info.complete = complete;
	info.error_text = error_text;
	line = cli_capture_format_done_json(&stamp, &info);
	emit_stdout_line(line);
	g_free(line);
}

static int write_live_command_error(const char *path, const char *command,
				    gboolean json_events,
				    const char *error_text)
{
	const char *err = error_text ? error_text : "command failed";

	if (json_events)
		emit_done_event_json(FALSE, "error", 0ULL, 0ULL, 0ULL,
				     "", FALSE, FALSE, err);
	return write_command_error(path, command, err);
}

static void write_capture_outcome(const char *json_path, const char *meta_file,
				  const char *format_id,
				  const char *output_file,
				  const struct channel_selection_state *channel_state,
				  uint64_t samplerate, int unitsize,
				  const struct cli_waveform_session_result *session_result,
				  gboolean success,
				  gboolean json_events,
				  const char *error_text)
{
	struct cli_capture_result capture_result;
	const char *reason_name = cli_waveform_session_stop_reason_name(
		session_result ? session_result->stop_reason : CLI_STOP_REASON_ERROR);
	uint64_t n_samples = session_result ? session_result->sample_count : 0ULL;
	uint64_t duration_ms = samples_to_duration_ms(n_samples, samplerate);
	gboolean file_written = session_result && session_result->file_written;
	gboolean complete = success && file_written;
	const char *written_file = file_written ? output_file : "";

	if (file_written && meta_file && *meta_file)
		cli_waveform_archive_write_metadata(LOGIC, channel_state,
						    meta_file, samplerate,
						    n_samples, unitsize);

	if (json_events) {
		emit_done_event_json(success, reason_name, n_samples, samplerate,
				     duration_ms, written_file, file_written,
				     complete, error_text);
	} else {
		pthread_mutex_lock(&stdout_emit_mutex);
		if (success) {
			printf("Captured %llu logic samples to %s\n",
			       (unsigned long long)n_samples, output_file);
			if (meta_file && *meta_file)
				printf("Metadata: %s\n", meta_file);
		}
		printf("[CAPTURE] done stop_reason=%s samples=%llu samplerate=%llu duration_ms=%llu file=%s file_written=%s complete=%s\n",
		       reason_name,
		       (unsigned long long)n_samples,
		       (unsigned long long)samplerate,
		       (unsigned long long)duration_ms,
		       written_file ? written_file : "",
		       file_written ? "true" : "false",
		       complete ? "true" : "false");
		fflush(stdout);
		pthread_mutex_unlock(&stdout_emit_mutex);
	}

	memset(&capture_result, 0, sizeof(capture_result));
	capture_result.mode = "logic";
	capture_result.output_format = format_id;
	capture_result.samples = n_samples;
	capture_result.samplerate = samplerate;
	capture_result.unitsize = unitsize;
	capture_result.file = written_file;
	capture_result.meta = file_written ? meta_file : NULL;
	capture_result.stop_reason = reason_name;
	capture_result.duration_ms = duration_ms;
	capture_result.started_at = (session_result && session_result->started_at[0]) ?
		session_result->started_at : NULL;
	capture_result.started_at_ms = session_result ?
		session_result->started_at_ms : 0ULL;
	capture_result.file_written = file_written;
	capture_result.complete = complete;
	cli_support_command_result_write_capture_result_json(
		json_path, success, &capture_result, error_text);
}

static void write_export_success(const char *json_path, const char *input_file,
				 const char *format_id, const char *output_file,
				 uint64_t samplerate, uint64_t n_samples,
				 int unitsize)
{
	struct cli_export_result export_result;

	printf("Exported %llu logic samples to %s\n",
	       (unsigned long long)n_samples, output_file);

	memset(&export_result, 0, sizeof(export_result));
	export_result.mode = "logic";
	export_result.input_file = input_file;
	export_result.output_format = format_id;
	export_result.samples = n_samples;
	export_result.samplerate = samplerate;
	export_result.unitsize = unitsize;
	export_result.file = output_file;
	cli_support_command_result_write_export_json(json_path, &export_result);
}

static void capture_state_reset_runtime(struct capture_runtime_state *state)
{
	if (!state)
		return;

	state->done = 0;
	state->error = 0;
	state->overflow = 0;
	state->sampling_started = 0;
	state->archive_write_error = 0;
	state->source_kind = CLI_WAVEFORM_SOURCE_LIVE_CAPTURE;
	state->state = CLI_CAPTURE_STATE_ARMED;
	state->json_events = FALSE;
	state->samplerate = 0;
	state->output_file = NULL;
	state->sample_bytes = 0;
	state->received_cross_bytes = 0;
	state->received_split_bytes = 0;
	state->capped_by_limit = 0;
	state->unitsize = 2;
	state->limit_samples = 0;
	state->hw_nch = 0;
	state->channel_state = NULL;
	memset(state->cross_leftover, 0, sizeof(state->cross_leftover));
	state->cross_leftover_len = 0;
	state->active_count = 0;
	state->started_at[0] = '\0';
	state->started_at_ms = 0;
	state->armed_mono_us = 0;
	state->started_mono_us = 0;
}

static void capture_state_destroy(struct capture_runtime_state *state)
{
	if (!state)
		return;
	g_free(state->batch_buf);
	state->batch_buf = NULL;
	state->batch_buf_cap = 0;
	pthread_cond_destroy(&state->cond);
	pthread_mutex_destroy(&state->mutex);
}

static void capture_state_init(struct capture_runtime_state *state)
{
	if (!state)
		return;

	memset(state, 0, sizeof(*state));
	pthread_mutex_init(&state->mutex, NULL);
	pthread_cond_init(&state->cond, NULL);
	capture_state_reset_runtime(state);
}

static void bind_capture_runtime(struct capture_runtime_state *runtime,
				 struct cli_waveform_archive *archive,
				 struct decode_runtime *decode_runtime)
{
	pthread_mutex_lock(&capture_bridge_mutex);
	capture_bridge.runtime = runtime;
	capture_bridge.archive = archive;
	capture_bridge.decode_runtime = decode_runtime;
	pthread_mutex_unlock(&capture_bridge_mutex);
}

void cli_waveform_session_bind_decode_runtime(
	struct decode_runtime *decode_runtime)
{
	bind_capture_runtime(NULL, NULL, decode_runtime);
}

void cli_waveform_session_unbind_decode_runtime(void)
{
	pthread_mutex_lock(&capture_bridge_mutex);
	capture_bridge.runtime = NULL;
	capture_bridge.archive = NULL;
	capture_bridge.decode_runtime = NULL;
	capture_bridge.stream_mode = CLI_STREAM_CAPTURE;
	pthread_mutex_unlock(&capture_bridge_mutex);
}

void cli_waveform_session_set_stream_mode(enum cli_stream_mode mode)
{
	capture_bridge.stream_mode = mode;
}

void cli_waveform_session_notify_decode_done(gboolean failed)
{
	struct capture_runtime_state *runtime = capture_bridge.runtime;

	if (!runtime)
		return;

	pthread_mutex_lock(&runtime->mutex);
	runtime->done = 1;
	if (failed)
		runtime->error = 1;
	pthread_cond_signal(&runtime->cond);
	pthread_mutex_unlock(&runtime->mutex);
}

static void timespec_add_msec(struct timespec *ts, uint64_t msec)
{
	ts->tv_sec += (time_t)(msec / 1000ULL);
	ts->tv_nsec += (long)((msec % 1000ULL) * 1000000ULL);
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec += 1;
		ts->tv_nsec -= 1000000000L;
	}
}

static int timespec_cmp(const struct timespec *lhs,
			const struct timespec *rhs)
{
	if (lhs->tv_sec < rhs->tv_sec)
		return -1;
	if (lhs->tv_sec > rhs->tv_sec)
		return 1;
	if (lhs->tv_nsec < rhs->tv_nsec)
		return -1;
	if (lhs->tv_nsec > rhs->tv_nsec)
		return 1;
	return 0;
}

static void capture_event_callback(struct capture_runtime_state *runtime,
				   int event)
{
	switch (event) {
	case DS_EV_COLLECT_TASK_START:
		break;
	case DS_EV_COLLECT_TASK_END:
	case DS_EV_COLLECT_TASK_END_BY_DETACHED:
		pthread_mutex_lock(&runtime->mutex);
		runtime->done = 1;
		pthread_cond_signal(&runtime->cond);
		pthread_mutex_unlock(&runtime->mutex);
		break;
	case DS_EV_COLLECT_TASK_END_BY_ERROR:
		pthread_mutex_lock(&runtime->mutex);
		runtime->done = 1;
		runtime->error = 1;
		pthread_cond_signal(&runtime->cond);
		pthread_mutex_unlock(&runtime->mutex);
		break;
	default:
		break;
	}
}

static int emit_logic_payload(struct capture_runtime_state *runtime,
			      struct cli_waveform_archive *archive,
			      const uint8_t *data,
			      uint64_t length,
			      uint16_t unitsize)
{
	uint64_t remaining_bytes;
	uint64_t max_bytes;
	uint64_t emit_len;
	int ret;

	if (!archive || !data || length == 0)
		return SR_ERR_ARG;
	if (runtime->done)
		return SR_OK;

	emit_len = length;
	if (runtime->limit_samples > 0) {
		max_bytes = runtime->limit_samples * (uint64_t)unitsize;
		if (runtime->sample_bytes >= max_bytes) {
			pthread_mutex_lock(&runtime->mutex);
			runtime->capped_by_limit = 1;
			runtime->done = 1;
			pthread_cond_signal(&runtime->cond);
			pthread_mutex_unlock(&runtime->mutex);
			return SR_OK;
		}
		remaining_bytes = max_bytes - runtime->sample_bytes;
		if (emit_len > remaining_bytes) {
			emit_len = remaining_bytes;
			pthread_mutex_lock(&runtime->mutex);
			runtime->capped_by_limit = 1;
			pthread_mutex_unlock(&runtime->mutex);
		}
	}

	ret = cli_waveform_archive_write_logic(archive, data, emit_len, unitsize);
	if (ret == SR_OK) {
		pthread_mutex_lock(&runtime->mutex);
		runtime->sample_bytes += emit_len;
		if (runtime->limit_samples > 0 &&
		    runtime->sample_bytes >=
			runtime->limit_samples * (uint64_t)unitsize) {
			runtime->capped_by_limit = 1;
			runtime->done = 1;
			runtime->state = CLI_CAPTURE_STATE_STOPPING;
			pthread_cond_signal(&runtime->cond);
		}
		pthread_mutex_unlock(&runtime->mutex);
	}
	return ret;
}

static void convert_one_group(struct capture_runtime_state *runtime,
			      const uint8_t *gp,
			      int nch,
			      int unitsize,
			      uint8_t *out)
{
	(void)nch;
	memset(out, 0, (size_t)(64 * unitsize));

	for (int idx = 0; idx < runtime->active_count; idx++) {
		int ch = runtime->active_slot[idx];
		int bit = runtime->active_bit[idx];
		const uint8_t *ch_bytes = gp + ch * 8;
		int out_byte_off = bit >> 3;
		uint8_t out_mask = (uint8_t)(1U << (bit & 7));

		for (int byte_idx = 0; byte_idx < 8; byte_idx++) {
			uint8_t v = ch_bytes[byte_idx];
			int base = byte_idx << 3;

			if (!v)
				continue;
			for (int bit_idx = 0; bit_idx < 8; bit_idx++) {
				if (v & (1U << bit_idx))
					out[(base + bit_idx) * unitsize + out_byte_off] |= out_mask;
			}
		}
	}
}

static int emit_parallel_groups(struct capture_runtime_state *runtime,
				struct cli_waveform_archive *archive,
				const uint8_t *src,
				size_t group_count,
				int nch,
				int unitsize)
{
	size_t grp_in = (size_t)nch * 8U;
	size_t batch_bytes;

	if (group_count == 0)
		return SR_OK;

	batch_bytes = group_count * (size_t)64 * (size_t)unitsize;
	if (batch_bytes > runtime->batch_buf_cap) {
		uint8_t *grown = g_realloc(runtime->batch_buf, batch_bytes);
		if (!grown)
			return SR_ERR_MALLOC;
		runtime->batch_buf = grown;
		runtime->batch_buf_cap = batch_bytes;
	}

	for (size_t group = 0; group < group_count; group++) {
		convert_one_group(runtime, src + (group * grp_in), nch, unitsize,
				  runtime->batch_buf + (group * (size_t)64 * (size_t)unitsize));
	}

	return emit_logic_payload(runtime, archive, runtime->batch_buf,
				  (uint64_t)batch_bytes,
				  (uint16_t)unitsize);
}

static void cross_to_parallel(struct capture_runtime_state *runtime,
			      struct cli_waveform_archive *archive,
			      const uint8_t *src,
			      size_t src_len,
			      int nch,
			      int unitsize)
{
	size_t grp_in = (size_t)nch * 8;
	const uint8_t *p = src;
	size_t remain = src_len;
	size_t full_groups;
	size_t emit_groups;

	if (runtime->cross_leftover_len > 0) {
		size_t need = grp_in - runtime->cross_leftover_len;

		if (remain >= need) {
			memcpy(runtime->cross_leftover +
			       runtime->cross_leftover_len,
			       p, need);
			if (emit_parallel_groups(runtime, archive,
						 runtime->cross_leftover,
						 1,
						 nch, unitsize) != SR_OK) {
				pthread_mutex_lock(&runtime->mutex);
				runtime->done = 1;
				runtime->error = 1;
				pthread_cond_signal(&runtime->cond);
				pthread_mutex_unlock(&runtime->mutex);
				return;
			}
			p += need;
			remain -= need;
			runtime->cross_leftover_len = 0;
		} else {
			memcpy(runtime->cross_leftover +
			       runtime->cross_leftover_len,
			       p, remain);
			runtime->cross_leftover_len += remain;
			return;
		}
	}

	full_groups = remain / grp_in;
	while (full_groups > 0) {
		emit_groups = full_groups > PARALLEL_EMIT_BATCH_GROUPS ?
		    PARALLEL_EMIT_BATCH_GROUPS : full_groups;
		if (emit_parallel_groups(runtime, archive, p,
					 emit_groups, nch, unitsize) != SR_OK) {
			pthread_mutex_lock(&runtime->mutex);
			runtime->done = 1;
			runtime->error = 1;
			pthread_cond_signal(&runtime->cond);
			pthread_mutex_unlock(&runtime->mutex);
			return;
		}
		p += emit_groups * grp_in;
		remain -= emit_groups * grp_in;
		full_groups -= emit_groups;
	}

	if (remain > 0) {
		memcpy(runtime->cross_leftover, p, remain);
		runtime->cross_leftover_len = remain;
	}
}

static void emit_armed_event(struct capture_runtime_state *runtime)
{
	struct cli_capture_timestamp stamp;
	uint64_t samplerate;
	int hw_nch;
	const char *output_file;
	gboolean json_events;

	if (!runtime || runtime->source_kind != CLI_WAVEFORM_SOURCE_LIVE_CAPTURE)
		return;

	cli_capture_timestamp_now(&stamp);
	pthread_mutex_lock(&runtime->mutex);
	if (runtime->armed_mono_us != 0) {
		pthread_mutex_unlock(&runtime->mutex);
		return;
	}
	runtime->armed_mono_us = stamp.mono_us;
	runtime->state = CLI_CAPTURE_STATE_ARMED;
	samplerate = runtime->samplerate;
	hw_nch = runtime->hw_nch;
	output_file = runtime->output_file;
	json_events = runtime->json_events;
	pthread_mutex_unlock(&runtime->mutex);

	if (json_events) {
		char *line = cli_capture_format_armed_json(&stamp, samplerate,
							   hw_nch, output_file);
		emit_stdout_line(line);
		g_free(line);
	} else {
		char buf[192];

		snprintf(buf, sizeof(buf),
			 "[CAPTURE] armed ts=%s epoch_ms=%llu mono_ms=%llu",
			 stamp.ts,
			 (unsigned long long)stamp.epoch_ms,
			 (unsigned long long)stamp.mono_ms);
		emit_stdout_line(buf);
	}
}

static void emit_sampling_started_event(struct capture_runtime_state *runtime)
{
	struct cli_capture_timestamp stamp;
	uint64_t samplerate;
	int hw_nch;
	gboolean json_events;

	if (!runtime || runtime->source_kind != CLI_WAVEFORM_SOURCE_LIVE_CAPTURE)
		return;

	cli_capture_timestamp_now(&stamp);
	pthread_mutex_lock(&runtime->mutex);
	if (runtime->sampling_started) {
		pthread_mutex_unlock(&runtime->mutex);
		return;
	}
	snprintf(runtime->started_at, sizeof(runtime->started_at), "%s", stamp.ts);
	runtime->started_at_ms = stamp.epoch_ms;
	runtime->started_mono_us = stamp.mono_us;
	runtime->sampling_started = 1;
	if (runtime->state == CLI_CAPTURE_STATE_ARMED)
		runtime->state = CLI_CAPTURE_STATE_SAMPLING;
	samplerate = runtime->samplerate;
	hw_nch = runtime->hw_nch;
	json_events = runtime->json_events;
	pthread_cond_signal(&runtime->cond);
	pthread_mutex_unlock(&runtime->mutex);

	if (json_events) {
		char *line = cli_capture_format_started_json(&stamp, samplerate,
							     hw_nch);
		emit_stdout_line(line);
		g_free(line);
	} else {
		char buf[192];

		snprintf(buf, sizeof(buf),
			 "[CAPTURE] sampling-started ts=%s epoch_ms=%llu mono_ms=%llu",
			 stamp.ts,
			 (unsigned long long)stamp.epoch_ms,
			 (unsigned long long)stamp.mono_ms);
		emit_stdout_line(buf);
	}
}

static void capture_datafeed_callback(const struct sr_dev_inst *sdi,
				      struct capture_runtime_state *runtime,
				      struct cli_waveform_archive *archive,
				      const struct sr_datafeed_packet *packet)
{
	const struct channel_selection_state *channel_state =
	    runtime->channel_state;

	(void)sdi;
	if (packet->type == SR_DF_HEADER)
		emit_sampling_started_event(runtime);
	if (packet->type == SR_DF_OVERFLOW) {
		pthread_mutex_lock(&runtime->mutex);
		runtime->overflow = 1;
		runtime->done = 1;
		runtime->state = CLI_CAPTURE_STATE_STOPPING;
		pthread_cond_signal(&runtime->cond);
		pthread_mutex_unlock(&runtime->mutex);
		return;
	}
	if (packet->type == SR_DF_LOGIC && archive) {
		const struct sr_datafeed_logic *logic =
		    (const struct sr_datafeed_logic *)packet->payload;

		if (logic && logic->data && logic->length > 0) {
			if (logic->format == LA_CROSS_DATA &&
			    runtime->hw_nch > 0) {
				pthread_mutex_lock(&runtime->mutex);
				runtime->received_cross_bytes += logic->length;
				pthread_mutex_unlock(&runtime->mutex);
				cross_to_parallel(runtime, archive,
				    (const uint8_t *)logic->data,
				    (size_t)logic->length,
				    runtime->hw_nch,
				    runtime->unitsize);
			} else {
				pthread_mutex_lock(&runtime->mutex);
				runtime->received_split_bytes += logic->length;
				pthread_mutex_unlock(&runtime->mutex);
				if (emit_logic_payload(runtime, archive,
						       (const uint8_t *)logic->data,
						       logic->length,
						       logic->unitsize) != SR_OK) {
					pthread_mutex_lock(&runtime->mutex);
					runtime->done = 1;
					runtime->error = 1;
					runtime->archive_write_error = 1;
					pthread_cond_signal(&runtime->cond);
					pthread_mutex_unlock(&runtime->mutex);
				}
			}
		}
	}
	if (packet->type == SR_DF_DSO) {
		const struct sr_datafeed_dso *dso =
		    (const struct sr_datafeed_dso *)packet->payload;
		unsigned nch = (unsigned)
		    (cli_source_channel_selection_enabled_count(channel_state) > 0 ?
		     cli_source_channel_selection_enabled_count(channel_state) : 1);

		if (dso && dso->data && dso->num_samples > 0 && !runtime->done) {
			uint64_t nsamp = (uint64_t)dso->num_samples;
			uint64_t have = runtime->sample_bytes / nch;
			uint64_t want = runtime->limit_samples ?
			    runtime->limit_samples : nsamp;

			if (have < want) {
				uint64_t remaining = want - have;
				uint64_t take = (nsamp < remaining) ? nsamp : remaining;
				size_t len = (size_t)take * nch;

				runtime->sample_bytes += len;
			}
			have = runtime->sample_bytes / nch;
			if (have >= want) {
				pthread_mutex_lock(&runtime->mutex);
				runtime->done = 1;
				pthread_cond_signal(&runtime->cond);
				pthread_mutex_unlock(&runtime->mutex);
			}
		}
	}
	if (packet->type == SR_DF_ANALOG) {
		const struct sr_datafeed_analog *analog =
		    (const struct sr_datafeed_analog *)packet->payload;
		unsigned nch = (unsigned)
		    (cli_source_channel_selection_enabled_count(channel_state) > 0 ?
		     cli_source_channel_selection_enabled_count(channel_state) : 1);

		if (analog && analog->data && analog->num_samples > 0 &&
		    !runtime->done) {
			uint64_t nsamp = (uint64_t)analog->num_samples;
			uint64_t have = runtime->sample_bytes / nch;
			uint64_t want = runtime->limit_samples ?
			    runtime->limit_samples : nsamp;

			if (have < want) {
				uint64_t remaining = want - have;
				uint64_t take = (nsamp < remaining) ? nsamp : remaining;
				size_t len = (size_t)take * nch;

				runtime->sample_bytes += len;
			}
			have = runtime->sample_bytes / nch;
			if (have >= want) {
				pthread_mutex_lock(&runtime->mutex);
				runtime->done = 1;
				pthread_cond_signal(&runtime->cond);
				pthread_mutex_unlock(&runtime->mutex);
			}
		}
	}
}

void cli_waveform_session_event_callback(int event)
{
	if (event == DS_EV_COLLECT_TASK_START && capture_bridge.runtime)
		emit_armed_event(capture_bridge.runtime);
	else if (event == DS_EV_DEVICE_RUNNING && capture_bridge.runtime)
		emit_sampling_started_event(capture_bridge.runtime);

	if (capture_bridge.stream_mode == CLI_STREAM_DECODE) {
		cli_decode_runtime_on_event(capture_bridge.decode_runtime, event);
		return;
	}

	if (!capture_bridge.runtime)
		return;

	capture_event_callback(capture_bridge.runtime, event);
}

void cli_waveform_session_datafeed_callback(
	const struct sr_dev_inst *sdi,
	const struct sr_datafeed_packet *packet)
{
	if (packet && packet->type == SR_DF_HEADER && capture_bridge.runtime)
		emit_sampling_started_event(capture_bridge.runtime);

	if (capture_bridge.stream_mode == CLI_STREAM_DECODE) {
		cli_decode_runtime_on_datafeed(capture_bridge.decode_runtime,
					 sdi, packet);
		return;
	}

	if (!capture_bridge.runtime || !capture_bridge.archive)
		return;

	capture_datafeed_callback(sdi, capture_bridge.runtime,
				  capture_bridge.archive, packet);
}

static int wait_for_waveform_session(struct capture_runtime_state *runtime,
				     enum cli_waveform_source_kind source_kind,
				     enum cli_stream_mode stream_mode,
				     uint64_t samplerate,
				     uint64_t limit_samples,
				     uint64_t time_msec)
{
	int64_t guard_deadline_us;
	int64_t wall_deadline_us = 0;
	int use_wall_deadline =
	    source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE &&
	    time_msec > 0;
	int wall_deadline_armed = 0;
	uint64_t guard_timeout_msec;

	guard_timeout_msec = cli_waveform_session_guard_timeout_msec(
		source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE,
		time_msec, samplerate, limit_samples);
	guard_deadline_us = g_get_monotonic_time() +
		(int64_t)guard_timeout_msec * 1000LL;

	while (!runtime->done) {
		int64_t now_us = g_get_monotonic_time();
		int64_t wait_until_us;
		int64_t wait_ms;
		struct timespec cond_deadline;
		int wait_rc;

		if (use_wall_deadline && !wall_deadline_armed &&
		    runtime->sampling_started) {
			wall_deadline_us = now_us + (int64_t)time_msec * 1000LL;
			wall_deadline_armed = 1;
		}

		if (source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE &&
		    cli_command_user_stop_requested()) {
			runtime->state = CLI_CAPTURE_STATE_STOPPING;
			break;
		}

		if (use_wall_deadline && wall_deadline_armed &&
		    now_us >= wall_deadline_us) {
			runtime->state = CLI_CAPTURE_STATE_STOPPING;
			break;
		}

		if (now_us >= guard_deadline_us) {
			runtime->error = 1;
			if (stream_mode == CLI_STREAM_DECODE)
				fprintf(stderr,
					"live protocol decode timed out waiting for stream end\n");
			break;
		}

		wait_until_us = guard_deadline_us;
		if (use_wall_deadline && wall_deadline_armed &&
		    wall_deadline_us < wait_until_us)
			wait_until_us = wall_deadline_us;
		if (source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE) {
			int64_t poll_until_us = now_us + 20000LL;
			if (poll_until_us < wait_until_us)
				wait_until_us = poll_until_us;
		}

		wait_ms = (wait_until_us - now_us + 999LL) / 1000LL;
		if (wait_ms < 1)
			wait_ms = 1;
		clock_gettime(CLOCK_REALTIME, &cond_deadline);
		timespec_add_msec(&cond_deadline, (uint64_t)wait_ms);
		wait_rc = pthread_cond_timedwait(&runtime->cond,
					       &runtime->mutex,
					       &cond_deadline);
		(void)wait_rc;
	}

	return runtime->error ? -1 : 0;
}

int cli_waveform_session_run(const struct cli_waveform_session_request *request,
			     struct cli_waveform_session_result *result,
			     const char **error_text_out)
{
	struct capture_runtime_state *runtime = NULL;
	struct cli_waveform_archive_request archive_request;
	struct cli_waveform_archive *archive = NULL;
	const char *error_text = NULL;
	int stop_timed_out = 0;
	int collect_joined = 0;
	int stream_bound = 0;
	int collect_started = 0;
	int mutex_locked = 0;
	int stdin_watcher_started = 0;
	int runtime_inited = 0;
	int rc = -1;

	if (result)
		memset(result, 0, sizeof(*result));
	if (error_text_out)
		*error_text_out = NULL;

	if (!request || !request->channel_state || request->unitsize <= 0) {
		error_text = "invalid waveform session request";
		goto done;
	}
	if (request->stream_mode == CLI_STREAM_DECODE &&
	    !request->decode_runtime) {
		error_text = "missing decode runtime";
		goto done;
	}
	if (request->output_kind == CLI_WAVEFORM_OUTPUT_SRZIP &&
	    (!request->output_sdi || !request->output_file ||
	     !request->output_file[0])) {
		error_text = "missing srzip output target";
		goto done;
	}
	if (request->output_kind == CLI_WAVEFORM_OUTPUT_DSL &&
	    (!request->output_file || !request->output_file[0])) {
		error_text = "missing dsl output target";
		goto done;
	}

	runtime = g_malloc0(sizeof(*runtime));
	if (!runtime) {
		error_text = "failed to allocate capture runtime state";
		goto done;
	}
	capture_state_init(runtime);
	runtime_inited = 1;
	runtime->source_kind = request->source_kind;
	runtime->state = CLI_CAPTURE_STATE_ARMED;
	runtime->json_events = request->json_events;
	runtime->samplerate = request->samplerate;
	runtime->output_file = request->output_file;
	runtime->channel_state = request->channel_state;
	runtime->limit_samples = request->limit_samples;
	runtime->unitsize = request->unitsize;
	runtime->hw_nch = request->hw_nch;
	for (int ch = 0; ch < request->hw_nch && ch < MAX_CH; ch++) {
		int bit = cli_source_channel_selection_output_bit_for_source_slot(
			request->channel_state, ch);
		if (bit >= 0) {
			runtime->active_slot[runtime->active_count] = ch;
			runtime->active_bit[runtime->active_count] = bit;
			runtime->active_count++;
		}
	}

	memset(&archive_request, 0, sizeof(archive_request));
	archive_request.output_kind = request->output_kind;
	archive_request.channel_state = request->channel_state;
	archive_request.output_sdi = request->output_sdi;
	archive_request.output_file = request->output_file;
	archive_request.samplerate = request->samplerate;
	archive_request.unitsize = request->unitsize;
	archive = cli_waveform_archive_create(&archive_request, &error_text);
	if (!archive)
		goto done;

	bind_capture_runtime(runtime, archive,
			     request->stream_mode == CLI_STREAM_DECODE ?
			     request->decode_runtime : NULL);
	cli_waveform_session_set_stream_mode(request->stream_mode);
	stream_bound = 1;

	if (request->source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE) {
		start_stdin_stop_watcher();
		stdin_watcher_started = 1;
	}

	pthread_mutex_lock(&runtime->mutex);
	mutex_locked = 1;
	runtime->done = 0;
	if (ds_start_collect() != SR_OK) {
		error_text = request->source_kind == CLI_WAVEFORM_SOURCE_OFFLINE_REPLAY ?
		    "failed to start offline session playback" :
		    "ds_start_collect failed";
		goto done;
	}
	collect_started = 1;

	wait_for_waveform_session(runtime, request->source_kind,
				  request->stream_mode, request->samplerate,
				  request->limit_samples, request->time_msec);
	runtime->state = CLI_CAPTURE_STATE_STOPPING;
	pthread_mutex_unlock(&runtime->mutex);
	mutex_locked = 0;

	(void)ds_request_stop_collect();
	if (ds_wait_collect(CLI_STOP_COLLECT_TIMEOUT_MS) == SR_OK) {
		collect_joined = 1;
	} else {
		stop_timed_out = 1;
		pthread_mutex_lock(&runtime->mutex);
		runtime->error = 1;
		pthread_mutex_unlock(&runtime->mutex);
		(void)ds_force_stop_collect();
		if (ds_wait_collect(CLI_HARD_CANCEL_WAIT_MS) == SR_OK)
			collect_joined = 1;
	}
	collect_started = 0;

	if (result) {
		pthread_mutex_lock(&runtime->mutex);
		result->sample_bytes = runtime->sample_bytes;
		result->sample_count = (uint64_t)request->unitsize > 0 ?
		    runtime->sample_bytes / (uint64_t)request->unitsize : 0;
		snprintf(result->started_at, sizeof(result->started_at), "%s",
			 runtime->started_at);
		result->started_at_ms = runtime->started_at_ms;
		pthread_mutex_unlock(&runtime->mutex);
	}

	if (runtime->error) {
		if (collect_joined && result && result->sample_count > 0 &&
		    !runtime->archive_write_error) {
			const char *fin_err = NULL;

			if (cli_waveform_archive_finalize(archive, &fin_err) == 0)
				result->file_written = TRUE;
		}
		if (result)
			result->stop_reason = stop_timed_out ?
				CLI_STOP_REASON_STOP_TIMEOUT :
				CLI_STOP_REASON_ERROR;
		if (!error_text) {
			if (stop_timed_out) {
				error_text = "capture stop timed out";
			} else {
				error_text = request->stream_mode == CLI_STREAM_DECODE ?
				    "live protocol decode timed out waiting for stream end" :
				    "waveform session error or timeout";
			}
		}
		goto done;
	}

	if (cli_waveform_archive_finalize(archive, &error_text) != 0) {
		if (result)
			result->stop_reason = CLI_STOP_REASON_ERROR;
		goto done;
	}
	if (result)
		result->file_written = TRUE;

	pthread_mutex_lock(&runtime->mutex);
	runtime->state = CLI_CAPTURE_STATE_DONE;
	pthread_mutex_unlock(&runtime->mutex);

	if (stdin_watcher_started) {
		stop_stdin_stop_watcher();
		stdin_watcher_started = 0;
	}

	cli_waveform_session_set_stream_mode(CLI_STREAM_CAPTURE);
	cli_waveform_session_unbind_decode_runtime();
	stream_bound = 0;

	{
		struct ds_collect_stats stats;
		uint64_t written_bytes = cli_waveform_archive_written_bytes(archive);
		uint64_t rx_total = runtime->received_cross_bytes +
				    runtime->received_split_bytes;
		uint64_t expected_out = runtime->received_split_bytes;

		memset(&stats, 0, sizeof(stats));
		(void)ds_get_collect_stats(&stats);

		if (runtime->hw_nch > 0 && runtime->received_cross_bytes > 0) {
			uint64_t grp_in = (uint64_t)runtime->hw_nch * 8ULL;
			expected_out += (runtime->received_cross_bytes / grp_in) *
					64ULL * (uint64_t)runtime->unitsize;
		}
		if (runtime->capped_by_limit && runtime->limit_samples > 0) {
			uint64_t limit_bytes = runtime->limit_samples *
					       (uint64_t)runtime->unitsize;
			if (expected_out > limit_bytes)
				expected_out = limit_bytes;
		}

		if (stats.device_dropped_bytes != 0 ||
		    stats.device_rx_bytes != stats.device_forwarded_bytes ||
		    (request->stream_mode == CLI_STREAM_CAPTURE &&
		     !runtime->overflow &&
		     (rx_total != stats.device_forwarded_bytes ||
		      written_bytes != runtime->sample_bytes ||
		      expected_out != runtime->sample_bytes))) {
			static char mismatch_buf[256];
			snprintf(mismatch_buf, sizeof(mismatch_buf),
				 "capture byte count mismatch: device_rx=%llu forwarded=%llu dropped=%llu callback_rx=%llu expected_out=%llu submitted=%llu written=%llu",
				 (unsigned long long)stats.device_rx_bytes,
				 (unsigned long long)stats.device_forwarded_bytes,
				 (unsigned long long)stats.device_dropped_bytes,
				 (unsigned long long)rx_total,
				 (unsigned long long)expected_out,
				 (unsigned long long)runtime->sample_bytes,
				 (unsigned long long)written_bytes);
			if (result)
				result->stop_reason = CLI_STOP_REASON_ERROR;
			error_text = mismatch_buf;
			goto done;
		}
	}

	{
		uint64_t expected = request->stream_mode == CLI_STREAM_CAPTURE ?
			cli_device_config_capture_expected_samples(
				request->limit_samples, request->samplerate,
				request->time_msec) : 0ULL;
		int user_stop = request->source_kind == CLI_WAVEFORM_SOURCE_LIVE_CAPTURE ?
			cli_command_user_stop_requested() : 0;
		enum cli_capture_stop_reason reason =
			cli_waveform_session_classify_stop_reason(
				0, user_stop, runtime->overflow,
				result ? result->sample_count : 0ULL, expected);

		if (result)
			result->stop_reason = reason;
		if (reason == CLI_STOP_REASON_DEVICE_LIMIT) {
			static char trunc_buf[192];
			if (runtime->overflow) {
				snprintf(trunc_buf, sizeof(trunc_buf),
					 "device buffer overflow: captured %llu samples before device limit",
					 (unsigned long long)(result ? result->sample_count : 0ULL));
			} else {
				snprintf(trunc_buf, sizeof(trunc_buf),
					 "capture stopped at device limit: got %llu samples, expected >= %llu (90%% of %llu)",
					 (unsigned long long)(result ? result->sample_count : 0ULL),
					 (unsigned long long)(expected - expected / 10ULL),
					 (unsigned long long)expected);
			}
			error_text = trunc_buf;
			goto done;
		}
	}

	rc = 0;

done:
	if (mutex_locked)
		pthread_mutex_unlock(&runtime->mutex);
	if (runtime_inited) {
		pthread_mutex_lock(&runtime->mutex);
		runtime->state = CLI_CAPTURE_STATE_DONE;
		pthread_mutex_unlock(&runtime->mutex);
	}
	if (stdin_watcher_started)
		stop_stdin_stop_watcher();
	if (collect_started && !collect_joined) {
		(void)ds_request_stop_collect();
		if (ds_wait_collect(CLI_STOP_COLLECT_TIMEOUT_MS) == SR_OK) {
			collect_joined = 1;
		} else {
			(void)ds_force_stop_collect();
			if (ds_wait_collect(CLI_HARD_CANCEL_WAIT_MS) == SR_OK)
				collect_joined = 1;
		}
	}
	if (stream_bound) {
		cli_waveform_session_set_stream_mode(CLI_STREAM_CAPTURE);
		cli_waveform_session_unbind_decode_runtime();
	}
	if (!collect_started || collect_joined) {
		cli_waveform_archive_destroy(archive);
		if (runtime_inited)
			capture_state_destroy(runtime);
		g_free(runtime);
	}
	if (error_text_out)
		*error_text_out = error_text;
	return rc;
}

int cli_waveform_session_run_live_command(const struct cli_command_shape *shape)
{
	struct decode_runtime *decode_runtime = NULL;
	struct channel_selection_state channel_state_storage;
	struct channel_selection_state *channel_state = &channel_state_storage;
	struct cli_logic_source logic_source;
	struct cli_waveform_session_request session_request;
	struct cli_waveform_session_result session_result;
	struct cli_device_capture_config_request capture_config_request;
	struct cli_device_capture_config_state capture_config_state;
	const char *command_name;
	const char *output_file;
	const char *meta_file;
	const char *json_path;
	const char *format_id;
	const char *session_error = NULL;
	uint64_t samplerate = 0;
	gboolean use_decode_export;
	gboolean use_dsl;
	gboolean json_events;
	int rc = 1;

	if (!shape)
		return write_command_error(NULL, "capture",
					   "missing command shape");

	use_decode_export = shape->kind == CLI_COMMAND_LIVE_DECODE;
	command_name = shape->command_name ? shape->command_name :
		       (use_decode_export ? "decode" : "capture");
	output_file = shape->output_file;
	meta_file = shape->meta_file;
	json_path = shape->json_file;
	format_id = shape->output_format_id ? shape->output_format_id : "srzip";
	use_dsl = shape->use_dsl_output;
	json_events = shape->json_events;

	cli_source_logic_init(&logic_source);
	memset(&session_request, 0, sizeof(session_request));
	memset(&session_result, 0, sizeof(session_result));
	memset(&capture_config_request, 0, sizeof(capture_config_request));
	memset(&capture_config_state, 0, sizeof(capture_config_state));

	if (!use_decode_export &&
	    cli_support_path_validate_output_target(output_file, &session_error) != 0) {
		fprintf(stderr, "invalid output file \"%s\": %s\n",
			output_file ? output_file : "",
			session_error ? session_error : "invalid path");
		rc = write_live_command_error(json_path, command_name,
					      json_events,
					      session_error ? session_error :
					      "invalid output file");
		goto done;
	}

	cli_source_channel_selection_reset_defaults(channel_state);
	if (shape->channels &&
	    cli_source_channel_selection_parse(channel_state, shape->channels) != 0) {
		rc = write_live_command_error(json_path, command_name,
					      json_events,
					      "invalid channel selection");
		goto done;
	}
	if (shape->trig_pos_arg)
		cli_source_channel_selection_set_trigger_pos_arg(
			channel_state, shape->trig_pos_arg);

	if (cli_source_logic_open_live(&logic_source, shape, channel_state,
				       &session_error) != 0) {
		rc = write_live_command_error(
			json_path, command_name, json_events,
			session_error ? session_error :
			"failed to prepare logic source");
		goto done;
	}
	samplerate = logic_source.samplerate;

	capture_config_request.samplerate = samplerate;
	capture_config_request.requested_sample_limit = shape->sample_limit;
	capture_config_request.time_msec = shape->time_msec;
	capture_config_request.capture_ratio =
		(uint64_t)cli_source_channel_selection_trigger_position(
			channel_state);
	if (cli_device_config_prepare_live_capture(&capture_config_request,
						   &capture_config_state,
						   &session_error) != 0) {
		fprintf(stderr, "%s\n",
			session_error ? session_error :
			"failed to prepare live capture config");
		rc = write_live_command_error(
			json_path, command_name, json_events,
			session_error ? session_error :
			"failed to prepare live capture config");
		goto done;
	}

	if (use_decode_export) {
		decode_runtime = cli_decode_runtime_create();
		if (!decode_runtime) {
			rc = write_live_command_error(json_path, command_name,
						      json_events,
						      "failed to allocate decode runtime");
			goto done;
		}
		if (cli_decode_runtime_prepare_live(decode_runtime,
						    shape,
						    logic_source.channels,
						    samplerate,
						    logic_source.source_label) != 0) {
			rc = write_live_command_error(
				json_path, command_name, json_events,
				cli_decode_runtime_error_text(decode_runtime));
			goto done;
		}
	}

	session_request.source_kind = CLI_WAVEFORM_SOURCE_LIVE_CAPTURE;
	session_request.stream_mode = use_decode_export ?
		CLI_STREAM_DECODE : CLI_STREAM_CAPTURE;
	session_request.output_kind = use_decode_export ?
		CLI_WAVEFORM_OUTPUT_NONE :
		(use_dsl ? CLI_WAVEFORM_OUTPUT_DSL : CLI_WAVEFORM_OUTPUT_SRZIP);
	session_request.channel_state = channel_state;
	session_request.output_sdi = logic_source.device.info.di;
	session_request.decode_runtime = decode_runtime;
	session_request.output_file = output_file;
	session_request.samplerate = samplerate;
	session_request.limit_samples =
		capture_config_state.runtime_limit_samples;
	session_request.time_msec = shape->time_msec;
	session_request.hw_nch = logic_source.hw_nch;
	session_request.unitsize = logic_source.unitsize;
	session_request.json_events = json_events;

	if (cli_waveform_session_run(&session_request, &session_result,
				     &session_error) != 0) {
		const char *err = session_error ? session_error :
			(use_decode_export ?
			 cli_decode_runtime_error_text(decode_runtime) :
			 "capture error or timeout");
		fprintf(stderr, "%s\n", err);
		if (use_decode_export) {
			rc = write_live_command_error(json_path, command_name,
						      json_events, err);
		} else {
			write_capture_outcome(json_path, meta_file, format_id,
					      output_file, channel_state,
					      samplerate, logic_source.unitsize,
					      &session_result, FALSE,
					      json_events, err);
			rc = 1;
		}
		goto done;
	}

	if (use_decode_export) {
		if (cli_decode_runtime_finalize_live(decode_runtime) != 0) {
			rc = write_live_command_error(
				json_path, command_name, json_events,
				cli_decode_runtime_error_text(decode_runtime));
			goto done;
		}

		if (json_events) {
			emit_done_event_json(
				TRUE,
				cli_waveform_session_stop_reason_name(
					session_result.stop_reason),
				session_result.sample_count,
				samplerate,
				samples_to_duration_ms(session_result.sample_count,
						       samplerate),
				"", TRUE, TRUE, NULL);
		} else {
			printf("Decoded %u stacks to %u files.\n",
			       shape->pd_stack_count,
			       shape->decode_output_count);
		}
		rc = 0;
		goto done;
	}

	write_capture_outcome(json_path, meta_file, format_id, output_file,
			      channel_state, samplerate, logic_source.unitsize,
			      &session_result, TRUE, json_events, NULL);
	rc = 0;

done:
	if (decode_runtime)
		cli_decode_runtime_destroy(decode_runtime);
	cli_source_logic_close(&logic_source);
	return rc;
}

int cli_waveform_session_run_export_command(const struct cli_command_shape *shape)
{
	struct channel_selection_state channel_state_storage;
	struct channel_selection_state *channel_state = &channel_state_storage;
	struct cli_logic_source logic_source;
	struct cli_srzip_session_conversion_request srzip_request;
	struct cli_srzip_session_conversion_result srzip_result;
	struct cli_waveform_session_request session_request;
	struct cli_waveform_session_result session_result;
	const char *session_error = NULL;
	const char *output_file;
	const char *json_path;
	const char *format_id;
	gboolean use_dsl;
	uint64_t samplerate = 0;
	int unitsize = 0;
	int rc = 1;

	if (!shape)
		return write_command_error(NULL, "export",
					   "missing command shape");

	output_file = shape->output_file;
	json_path = shape->json_file;
	format_id = shape->output_format_id ? shape->output_format_id : "srzip";
	use_dsl = shape->use_dsl_output;

	cli_source_logic_init(&logic_source);
	memset(&srzip_request, 0, sizeof(srzip_request));
	memset(&srzip_result, 0, sizeof(srzip_result));
	memset(&session_request, 0, sizeof(session_request));
	memset(&session_result, 0, sizeof(session_result));
	cli_source_channel_selection_reset_defaults(channel_state);

	if (shape->channels &&
	    cli_source_channel_selection_parse(channel_state, shape->channels) != 0) {
		rc = write_command_error(json_path, "export",
					 "invalid channel selection");
		goto done;
	}
	if (cli_support_path_validate_output_target(output_file, &session_error) != 0) {
		fprintf(stderr, "invalid output file \"%s\": %s\n",
			output_file ? output_file : "",
			session_error ? session_error : "invalid path");
		rc = write_command_error(json_path, "export",
					 session_error ? session_error :
					 "invalid output file");
		goto done;
	}
	if (!cli_device_selected_input_is_session(shape->input_file)) {
		rc = write_command_error(
			json_path, "export",
			"stage-1 offline export input must be a local .dsl or .sr file");
		goto done;
	}
	if (!g_file_test(shape->input_file, G_FILE_TEST_IS_REGULAR)) {
		rc = write_command_error(json_path, "export",
					 "offline export input file not found");
		goto done;
	}

	if (cli_waveform_srzip_session_input_is_srzip(shape->input_file)) {
		if (!use_dsl) {
			rc = write_command_error(
				json_path, "export",
				"stage-1 offline .sr export currently supports dsl output only");
			goto done;
		}

		srzip_request.input_file = shape->input_file;
		srzip_request.output_file = output_file;
		srzip_request.channel_state = channel_state;
		srzip_request.has_requested_channels =
			shape->channels && *shape->channels;
		if (cli_waveform_srzip_session_convert_to_dsl(
			&srzip_request, &srzip_result, &session_error) != 0) {
			rc = write_command_error(
				json_path, "export",
				session_error ? session_error :
				"failed to export dsl from srzip input");
			goto done;
		}

		write_export_success(json_path, shape->input_file, format_id,
				     output_file, srzip_result.samplerate,
				     srzip_result.sample_count,
				     srzip_result.unitsize);
		rc = 0;
		goto done;
	}

	if (cli_source_logic_open_input(&logic_source, shape, channel_state, FALSE,
					&session_error) != 0) {
		rc = write_command_error(
			json_path, "export",
			session_error ? session_error :
			"failed to prepare logic source");
		goto done;
	}
	samplerate = logic_source.samplerate;
	unitsize = logic_source.unitsize;

	session_request.source_kind = CLI_WAVEFORM_SOURCE_OFFLINE_REPLAY;
	session_request.stream_mode = CLI_STREAM_CAPTURE;
	session_request.output_kind = use_dsl ?
		CLI_WAVEFORM_OUTPUT_DSL : CLI_WAVEFORM_OUTPUT_SRZIP;
	session_request.channel_state = channel_state;
	session_request.output_sdi = logic_source.device.info.di;
	session_request.output_file = output_file;
	session_request.samplerate = samplerate;
	session_request.limit_samples = 0;
	session_request.time_msec = 0;
	session_request.hw_nch = logic_source.hw_nch;
	session_request.unitsize = unitsize;

	if (cli_waveform_session_run(&session_request, &session_result,
				     &session_error) != 0) {
		rc = write_command_error(
			json_path, "export",
			session_error ? session_error :
			"offline export error or timeout");
		goto done;
	}

	write_export_success(json_path, shape->input_file, format_id, output_file,
			     samplerate, session_result.sample_count, unitsize);
	rc = 0;

done:
	cli_source_logic_close(&logic_source);
	return rc;
}
