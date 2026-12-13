/*
 * app/app_paths_c.h - C-compatible access to the Tri_Player user-data directory.
 *
 * This small ABI boundary lets C device modules obtain persistent file paths
 * without depending on the C++ filesystem interface in app_paths.h. The helper
 * returns a UTF-16 Windows path for a filename below the current user's
 * Tri_Player data directory.
 *
 * app_paths_user_data_file_w(filename, output, output_count)
 *   Writes the full path as a NUL-terminated wchar_t string. output_count is the
 *   buffer capacity in wchar_t elements, including space for the terminator.
 *   Returns 1 on success and 0 for invalid arguments, directory-creation
 *   failure, or a path that does not fit in the supplied buffer.
 *
 * Keep this header valid in both C and C++ translation units; the extern "C"
 * declaration prevents C++ name mangling for C callers.
 */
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
