/*
 * session_timeout_test.c - waveform-session timeout policy tests.
 */

#include "session_timeout.h"

#include <stdint.h>
#include <stdio.h>

static int failures;

static void expect_timeout(const char *name, uint64_t expected,
			   uint64_t actual)
{
	if (actual == expected)
		return;

	fprintf(stderr, "%s: expected %llu ms, got %llu ms\n", name,
		(unsigned long long)expected, (unsigned long long)actual);
	failures++;
}

int main(void)
{
	expect_timeout("offline-default", 120000ULL,
		cli_waveform_session_guard_timeout_msec(
			0, 180000ULL,
			2000000ULL, 360000000ULL));
	expect_timeout("time-180s", 300000ULL,
		cli_waveform_session_guard_timeout_msec(
			1, 180000ULL,
			2000000ULL, 0ULL));
	expect_timeout("samples-180s", 300000ULL,
		cli_waveform_session_guard_timeout_msec(
			1, 0ULL,
			2000000ULL, 360000000ULL));
	expect_timeout("samples-round-up", 121001ULL,
		cli_waveform_session_guard_timeout_msec(
			1, 0ULL,
			2000000ULL, 2000001ULL));
	expect_timeout("unknown-live-default", 120000ULL,
		cli_waveform_session_guard_timeout_msec(
			1, 0ULL, 0ULL, 0ULL));
	expect_timeout("time-overflow-saturates", UINT64_MAX,
		cli_waveform_session_guard_timeout_msec(
			1, UINT64_MAX, 0ULL, 0ULL));
	expect_timeout("samples-overflow-saturates", UINT64_MAX,
		cli_waveform_session_guard_timeout_msec(
			1, 0ULL, 1ULL, UINT64_MAX));

	if (failures)
		return 1;
	printf("session_timeout_test: PASS\n");
	return 0;
}
