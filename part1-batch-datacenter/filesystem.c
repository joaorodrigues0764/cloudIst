#define _XOPEN_SOURCE 700

#include "filesystem.h"

#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

#include <dirent.h>
#include <errno.h>
#include "constants.h"


int path_exists(const char *path){
  struct stat st;

  if (stat(path, &st) != 0)
    return 0;

  return S_ISDIR(st.st_mode);
}

int file_exists(const char *path){
  struct stat st;

  if (stat(path, &st) != 0)
    return 0;

  return S_ISREG(st.st_mode);
}

int absolute_path(const char *path, char *buffer, size_t size){
  char *resolved = realpath(path, NULL);

  if (resolved == NULL)
    return 1;

  if (strlen(resolved) >= size) {
    free(resolved);
    return 1;
  }

  strcpy(buffer, resolved);

  free(resolved);
  return 0;
}


static int compare_file_paths(const void *a, const void *b) {
    const char *first = *(const char * const *)a;
    const char *second = *(const char * const *)b;

    return strcmp(first, second);
}

static void free_file_paths(char **files, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(files[i]);
    }

    free(files);
}

int listFiles(const char *input_Dir, const char *typeFile, char ***files) {
    if (input_Dir == NULL || typeFile == NULL || files == NULL) {
        return -1;
    }

    *files = NULL;

    DIR *dir = opendir(input_Dir);

    if (dir == NULL) {
        return -1;
    }

    char **result = NULL;
    size_t count = 0;
    size_t type_len = strlen(typeFile);
    int failed = 0;

    while (1) {
        errno = 0;
        struct dirent *current = readdir(dir);

        if (current == NULL) {
            if (errno != 0) {
                failed = 1;
            }

            break;
        }

        size_t name_len = strlen(current->d_name);

        if (name_len < type_len) {
            continue;
        }

        if (strcmp(current->d_name + name_len - type_len, typeFile) != 0) {
            continue;
        }

        size_t path_len = strlen(input_Dir) + name_len + 2;
        char *full_path = malloc(path_len);

        if (full_path == NULL) {
            failed = 1;
            break;
        }

        int length = snprintf(
            full_path,
            path_len,
            "%s/%s",
            input_Dir,
            current->d_name
        );

        if (length < 0 || (size_t)length >= path_len) {
            free(full_path);
            failed = 1;
            break;
        }

        struct stat st;

        if (stat(full_path, &st) != 0) {
            free(full_path);
            continue;
        }

        if (!S_ISREG(st.st_mode)) {
            free(full_path);
            continue;
        }

        if (count >= (size_t)INT_MAX) {
            free(full_path);
            failed = 1;
            break;
        }

        char **tmp = realloc(result, (count + 1) * sizeof(*result));

        if (tmp == NULL) {
            free(full_path);
            failed = 1;
            break;
        }

        result = tmp;
        result[count] = full_path;
        count++;
    }

    if (closedir(dir) != 0) {
        failed = 1;
    }

    if (failed) {
        free_file_paths(result, count);
        return -1;
    }

    if (count > 1) {
        qsort(result, count, sizeof(*result), compare_file_paths);
    }

    *files = result;

    return (int)count;
}

// Copies a file using POSIX file descriptors and handles partial writes.
static int copy_file(const char *source, const char *destination, mode_t mode) {
    int source_fd = open(source, O_RDONLY);

    if (source_fd == -1) {
        return 1;
    }

    mode_t safe_mode = (mode & 0777) | S_IRUSR | S_IWUSR;
    int destination_fd = open(destination, O_WRONLY | O_CREAT | O_TRUNC, safe_mode);

    if (destination_fd == -1) {
        close(source_fd);
        return 1;
    }

    char buffer[4096];
    ssize_t bytes_read;
    int result = 0;

    while (1) {
        bytes_read = read(source_fd, buffer, sizeof(buffer));

        if (bytes_read <= 0) {
            break;
        }

        ssize_t total_written = 0;

        while (total_written < bytes_read) {
            char *write_position = buffer + total_written;
            size_t amount_to_write = (size_t)(bytes_read - total_written);
            
            ssize_t bytes_written = write(destination_fd, write_position, amount_to_write);

            if (bytes_written <= 0) {
                result = 1;
                break;
            }

            total_written += bytes_written;
        }

        if (result != 0) {
            break;
        }
    }

    if (bytes_read < 0) {
        result = 1;
    }

    int close_source_status = close(source_fd);
    if (close_source_status != 0) {
        result = 1;
    }

    int close_dest_status = close(destination_fd);
    if (close_dest_status != 0) {
        result = 1;
    }

    return result;
}

// Recursively copies directories and regular files while preserving
// the directory structure.
static int copy_directory(const char *source_dir, const char *dest_dir) {
    DIR *dir = opendir(source_dir);

    if (dir == NULL) {
        return 1;
    }

    struct dirent *entry;
    int result = 0;

    while (1) {
        entry = readdir(dir);
        if (entry == NULL) {
            break;
        }

        int is_dot = (strcmp(entry->d_name, ".") == 0);
        int is_dotdot = (strcmp(entry->d_name, "..") == 0);

        if (is_dot || is_dotdot) {
            continue;
        }

        char source_path[MAX_PATH_SIZE];
        char destination_path[MAX_PATH_SIZE];

        int source_length = snprintf(source_path, sizeof(source_path), "%s/%s",
                                     source_dir, entry->d_name);
        int destination_length = snprintf(destination_path, sizeof(destination_path),
                                          "%s/%s", dest_dir, entry->d_name);

        if (source_length < 0 || (size_t)source_length >= sizeof(source_path) ||
            destination_length < 0 || (size_t)destination_length >= sizeof(destination_path)) {
            fprintf(stderr, "Directory entry path is too long.\n");
            result = 1;
            break;
        }

        struct stat st;
        int stat_status = stat(source_path, &st);

        if (stat_status != 0) {
            result = 1;
            break;
        }

        int is_directory = S_ISDIR(st.st_mode);
        int is_regular_file = S_ISREG(st.st_mode);

        if (is_directory) {
            mode_t dir_mode = (st.st_mode & 0777) | S_IRWXU;
            int mkdir_status = mkdir(destination_path, dir_mode);

            if (mkdir_status != 0 && errno != EEXIST) {
                result = 1;
                break;
            }

            int copy_dir_status = copy_directory(source_path, destination_path);
            if (copy_dir_status != 0) {
                result = 1;
                break;
            }
        } 
        else if (is_regular_file) {
            int copy_file_status = copy_file(source_path, destination_path, st.st_mode);
            if (copy_file_status != 0) {
                result = 1;
                break;
            }
        } 
        else {
            result = 1;
            break;
        }
    }

    int close_dir_status = closedir(dir);
    if (close_dir_status != 0) {
        result = 1;
    }

    return result;
}

// Copies the contents of the source directory into an existing destination
// directory without creating an extra source directory level.
int copy_directory_contents(const char *source_dir, const char *dest_dir) {
  
  if (!path_exists(source_dir)) {
    return 1;
  }

  if (!path_exists(dest_dir)) {
    return 1;
  }

  return copy_directory(source_dir, dest_dir);
}
