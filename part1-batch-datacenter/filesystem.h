#ifndef FILESYSTEM__H
#define FILESYSTEM__H

#include <stddef.h>

/**
 * Checks whether a path exists and is a directory.
 *
 * @param path Directory path.
 *
 * @return 1 if it exists and is a directory, 0 otherwise.
 */
int path_exists(const char *path);

/**
 * Checks whether a path exists and is a regular file.
 *
 * @param path File path.
 *
 * @return 1 if it exists and is a regular file, 0 otherwise.
 */
int file_exists(const char *path);

/**
 * Converts the given path into an absolute path, resolving symbolic links,
 * relative components ('.' and '..'), and redundant separators. The resolved
 * path is copied into the provided buffer.
 *
 * @param path Path to resolve.
 * @param buffer Destination buffer where the absolute path will be stored.
 * @param size Size of the destination buffer, in bytes.
 *
 * @return 0 if the path was successfully resolved and copied to the buffer
 * @return 1 if the path could not be resolved or the buffer is too small.
 */
int absolute_path(const char *path, char *buffer, size_t size);

/**
 * Finds regular files in a directory whose names end with the given extension.
 * The returned paths are sorted alphabetically.
 *
 * @param input_Dir Directory to search.
 * @param typeFile File extension to filter, such as ".conf".
 * @param files Address of the array that will contain the allocated file paths.
 *
 * @return Number of files found, 0 if no files match, or -1 on error.
 */
int listFiles(const char *input_Dir, const char *typeFile, char ***files);

/**
 * Copies all files and subdirectories from source_dir to dest_dir.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int copy_directory_contents(const char *source_dir, const char *dest_dir);

#endif // FILESYSTEM__H