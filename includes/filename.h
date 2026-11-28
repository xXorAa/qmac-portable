#ifndef QMAC_FILENAME_H
#define QMAC_FILENAME_H

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum filename_result { FILENAME_MISSING, FILENAME_FOUND, FILENAME_AMBIGUOUS, FILENAME_NOMEM };

static int filename_regular(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

/* A case-only match takes precedence over a separator alias. */
static int filename_rank(const char *requested, const char *actual) {
    int rank = 2;
    for (; *requested && *actual; ++requested, ++actual) {
        if (tolower((unsigned char)*requested) == tolower((unsigned char)*actual))
            continue;
        if ((*requested == '_' && *actual == '.') || (*requested == '.' && *actual == '_'))
            rank = 1;
        else
            return 0;
    }
    return *requested || *actual ? 0 : rank;
}

static enum filename_result resolve_filename(const char *path, char **resolved) {
    *resolved = NULL;
    if (filename_regular(path)) {
        size_t length = strlen(path) + 1;
        *resolved = malloc(length);
        if (!*resolved)
            return FILENAME_NOMEM;
        memcpy(*resolved, path, length);
        return FILENAME_FOUND;
    }

    const char *separator = strrchr(path, '/');
#ifdef _WIN32
    const char *backslash = strrchr(path, '\\');
    if (backslash && (!separator || backslash > separator))
        separator = backslash;
#endif
    const char *basename = separator ? separator + 1 : path;
    size_t prefix = (size_t)(basename - path);
    char *directory = malloc(prefix + 2);
    if (!directory)
        return FILENAME_NOMEM;
    if (prefix) {
        memcpy(directory, path, prefix);
        directory[prefix] = 0;
    } else {
        strcpy(directory, ".");
    }
    DIR *dir = opendir(directory);
    free(directory);
    if (!dir)
        return FILENAME_MISSING;

    int best = 0, ambiguous = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        int rank = filename_rank(basename, entry->d_name);
        if (!rank || rank < best)
            continue;
        size_t length = strlen(entry->d_name) + 1;
        char *candidate = malloc(prefix + length);
        if (!candidate) {
            closedir(dir);
            free(*resolved);
            *resolved = NULL;
            return FILENAME_NOMEM;
        }
        memcpy(candidate, path, prefix);
        memcpy(candidate + prefix, entry->d_name, length);
        if (!filename_regular(candidate)) {
            free(candidate);
        } else if (rank == best) {
            free(candidate);
            ambiguous = 1;
        } else {
            free(*resolved);
            *resolved = candidate;
            best = rank;
            ambiguous = 0;
        }
    }
    closedir(dir);
    if (ambiguous) {
        free(*resolved);
        *resolved = NULL;
        return FILENAME_AMBIGUOUS;
    }
    return *resolved ? FILENAME_FOUND : FILENAME_MISSING;
}
#endif
