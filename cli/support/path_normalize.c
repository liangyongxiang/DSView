#include "path_normalize.h"

#include <string.h>

int cli_support_path_normalize_for_platform(const char *raw_path,
					    gboolean is_windows,
					    char **normalized_out,
					    const char **error_text_out)
{
	if (normalized_out)
		*normalized_out = NULL;
	if (error_text_out)
		*error_text_out = NULL;
	if (!raw_path || !*raw_path) {
		if (error_text_out)
			*error_text_out = "empty file path";
		return -1;
	}

	if (is_windows && raw_path[0] == '/') {
		if (raw_path[1] == '/') {
			if (normalized_out)
				*normalized_out = g_strdup(raw_path);
			return 0;
		}
		if (g_ascii_isalpha(raw_path[1]) &&
		    (raw_path[2] == '/' || raw_path[2] == '\0')) {
			char drive = g_ascii_toupper(raw_path[1]);
			const char *rest = raw_path[2] == '/' ? raw_path + 2 : "/";

			if (normalized_out)
				*normalized_out = g_strdup_printf("%c:%s", drive, rest);
			return 0;
		}
		if (error_text_out)
			*error_text_out =
				"unsupported POSIX path on Windows; use Windows path (C:\\...) or MSYS drive path (/c/...)";
		return -1;
	}

	if (normalized_out)
		*normalized_out = g_strdup(raw_path);
	return 0;
}

int cli_support_path_normalize(const char *raw_path,
			       char **normalized_out,
			       const char **error_text_out)
{
#ifdef _WIN32
	return cli_support_path_normalize_for_platform(raw_path, TRUE,
						       normalized_out,
						       error_text_out);
#else
	return cli_support_path_normalize_for_platform(raw_path, FALSE,
						       normalized_out,
						       error_text_out);
#endif
}

int cli_support_path_validate_output_target(const char *path,
					    const char **error_text_out)
{
	char *dirname;

	if (error_text_out)
		*error_text_out = NULL;
	if (!path || !*path) {
		if (error_text_out)
			*error_text_out = "missing output file path";
		return -1;
	}
	if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
		if (error_text_out)
			*error_text_out = "output path is a directory";
		return -1;
	}

	dirname = g_path_get_dirname(path);
	if (dirname && *dirname && strcmp(dirname, ".") != 0 &&
	    !g_file_test(dirname, G_FILE_TEST_IS_DIR)) {
		g_free(dirname);
		if (error_text_out)
			*error_text_out = "output parent directory does not exist";
		return -1;
	}
	g_free(dirname);
	return 0;
}
