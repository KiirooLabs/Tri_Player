#ifndef APP_APP_PATHS_C_H
#define APP_APP_PATHS_C_H

#include <stddef.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

int app_paths_user_data_file_w(const wchar_t* filename, wchar_t* output, size_t output_count);

#ifdef __cplusplus
}
#endif

#endif
