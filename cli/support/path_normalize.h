#ifndef DSVIEW_CLI_PATH_NORMALIZE_H
#define DSVIEW_CLI_PATH_NORMALIZE_H

#include <glib.h>

int cli_support_path_normalize_for_platform(const char *raw_path,
					    gboolean is_windows,
					    char **normalized_out,
					    const char **error_text_out);
int cli_support_path_normalize(const char *raw_path,
			       char **normalized_out,
			       const char **error_text_out);
int cli_support_path_validate_output_target(const char *path,
					    const char **error_text_out);

#endif
