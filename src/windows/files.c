/* SPDX-License-Identifier: MIT */
#include <direct.h>
#include <errno.h>
#include <io.h>
#include <windows.h>
/* These headers use Win32 types from windows.h. */
#include <sddl.h>
#include <winioctl.h>

#include "xalloc.h"
#include "system/fd.h"
#include "system/fs.h"
#include "system/path.h"
#include "system/rand.h"

char *win_getcwd(char *buf, int size)
{
    char *cwd = _getcwd(buf, size);
    for (char *p = cwd; p && *p; p++)
        if (*p == '\\')
            *p = '/';
    return cwd;
}

int win_replace(const char *source, const char *destination)
{
    if (MoveFileExA(source, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return 0;
    errno = EACCES;
    return -1;
}

/* The CRT reports zero for st_ino. Compare open handles so aliases and hard links match. */
int win_same_file(int left_fd, int right_fd)
{
    HANDLE left = (HANDLE)_get_osfhandle(left_fd);
    HANDLE right = (HANDLE)_get_osfhandle(right_fd);
    if (GetFileType(left) != FILE_TYPE_DISK || GetFileType(right) != FILE_TYPE_DISK)
        return 0;
    FILE_ID_INFO a, b;
    if (GetFileInformationByHandleEx(left, FileIdInfo, &a, sizeof(a)) &&
        GetFileInformationByHandleEx(right, FileIdInfo, &b, sizeof(b)))
        return a.VolumeSerialNumber == b.VolumeSerialNumber &&
               !memcmp(&a.FileId, &b.FileId, sizeof(a.FileId));

    BY_HANDLE_FILE_INFORMATION x, y;
    return GetFileInformationByHandle(left, &x) && GetFileInformationByHandle(right, &y) &&
           x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}

int win_replace_project(const char *source, const char *destination, int existed)
{
    /* Never fall back to overwriting an existing file without preserving its security. */
    if (existed ? ReplaceFileA(destination, source, NULL, 0, NULL, NULL)
                : MoveFileExA(source, destination, MOVEFILE_WRITE_THROUGH))
        return 0;
    errno = EACCES;
    return -1;
}

/* Use the token user, not the default owner (which can be the Administrators group).
 * Protect the DACL from grants inherited from a shared parent directory. */
static PSECURITY_DESCRIPTOR private_descriptor(void)
{
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return NULL;
    DWORD length = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &length);
    TOKEN_USER *user = length ? xmalloc(length) : NULL;
    char *sid = NULL;
    if (user && GetTokenInformation(token, TokenUser, user, length, &length))
        ConvertSidToStringSidA(user->User.Sid, &sid);
    CloseHandle(token);
    free(user);
    if (!sid)
        return NULL;
    char *sddl = xasprintf("O:%sD:P(A;OICI;FA;;;%s)", sid, sid);
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = NULL;
    ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &descriptor, NULL);
    free(sddl);
    return descriptor;
}

static int protect_existing(HANDLE file, PSECURITY_DESCRIPTOR descriptor, int directory)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info) ||
        !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        (!directory && info.nNumberOfLinks != 1))
        return 0;
    return SetKernelObjectSecurity(
        file, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor);
}

static int private_directory(const char *path, SECURITY_ATTRIBUTES *security)
{
    if (CreateDirectoryA(path, security))
        return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HANDLE dir = CreateFileA(path, FILE_READ_ATTRIBUTES | WRITE_DAC,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (dir != INVALID_HANDLE_VALUE) {
            int ok = protect_existing(dir, security->lpSecurityDescriptor, 1);
            CloseHandle(dir);
            if (ok)
                return 0;
        }
    }
    errno = EACCES;
    return -1;
}

/* Prompt history can create the project directory before the first session record.
 * Only change permissions under our own sessions root, never for a user-supplied path. */
int win_prepare_session_parent(const char *path)
{
    char *root = xdg_hax_state_path("sessions");
    if (!root)
        return 0;
    char *parent = xstrdup(path);
    char *state = xstrdup(root);
    int result = 0;
    size_t n = strlen(root);
    if (!path_climb_to_parent(parent) || strncmp(parent, root, n) || parent[n] != '/' ||
        !parent[n + 1] || strpbrk(parent + n + 1, "/\\") || !strcmp(parent + n + 1, ".") ||
        !strcmp(parent + n + 1, "..") || !path_climb_to_parent(state))
        goto out;
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security),
                                    .lpSecurityDescriptor = private_descriptor()};
    if (!security.lpSecurityDescriptor) {
        errno = EACCES;
        result = -1;
        goto out;
    }
    if (fs_mkdir_p(state) < 0 || private_directory(root, &security) < 0 ||
        private_directory(parent, &security) < 0)
        result = -1;
    LocalFree(security.lpSecurityDescriptor);
out:
    free(state);
    free(parent);
    free(root);
    return result;
}

int fs_open_private(const char *path, int flags)
{
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security),
                                    .lpSecurityDescriptor = private_descriptor()};
    if (!security.lpSecurityDescriptor) {
        errno = EACCES;
        return -1;
    }
    DWORD disposition = !(flags & O_CREAT) ? OPEN_EXISTING
                        : (flags & O_EXCL) ? CREATE_NEW
                                           : OPEN_ALWAYS;
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE | WRITE_DAC,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &security,
                              disposition, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    DWORD error = GetLastError();
    int fd = -1;
    if (file == INVALID_HANDLE_VALUE) {
        errno = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS      ? EEXIST
                : error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT
                                                                                 : EACCES;
        goto out;
    }
    /* CreateFile ignores the supplied descriptor on reopen. Tighten older files before
     * appending, but never change the permissions of a redirected or multiply linked file. */
    if (disposition == OPEN_EXISTING || error == ERROR_ALREADY_EXISTS) {
        if (!protect_existing(file, security.lpSecurityDescriptor, 0)) {
            errno = EACCES;
            goto out;
        }
    }
    if ((flags & O_TRUNC) && !SetEndOfFile(file)) {
        errno = EIO;
        goto out;
    }
    fd = _open_osfhandle((intptr_t)file,
                         _O_BINARY | _O_NOINHERIT | (flags & (O_APPEND | O_RDWR | O_WRONLY)));
out:
    if (file != INVALID_HANDLE_VALUE && fd < 0)
        CloseHandle(file);
    LocalFree(security.lpSecurityDescriptor);
    return fd;
}

int win_lock(int fd)
{
    OVERLAPPED range = {0};
    if (LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &range))
        return 0;
    errno = EACCES;
    return -1;
}

long win_mtime_nsec(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA attrs;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &attrs))
        return 0;
    ULARGE_INTEGER ticks = {.LowPart = attrs.ftLastWriteTime.dwLowDateTime,
                            .HighPart = attrs.ftLastWriteTime.dwHighDateTime};
    return (long)(ticks.QuadPart % 10000000) * 100;
}

int win_touch(const char *path)
{
    HANDLE file = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return -1;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    int ok = SetFileTime(file, NULL, NULL, &now);
    CloseHandle(file);
    return ok ? 0 : -1;
}

/* The SDK's REPARSE_DATA_BUFFER is in the driver headers. Offsets and lengths in its
 * symbolic-link payload are in bytes, relative to the start of the name buffer. */
struct symlink_data {
    DWORD tag;
    WORD length, reserved;
    WORD offset, name_len, print_offset, print_len;
    DWORD flags;
    WCHAR names[];
};

static char *read_link(const char *path, int *is_link)
{
    HANDLE file =
        CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        errno = EACCES;
        return NULL;
    }
    /* Cloud placeholders have reparse data but do not redirect the file name. */
    FILE_ATTRIBUTE_TAG_INFO info;
    if (GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info)) &&
        !IsReparseTagNameSurrogate(info.ReparseTag)) {
        CloseHandle(file);
        *is_link = 0;
        return NULL;
    }
    struct symlink_data *link = xmalloc(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    DWORD bytes = 0;
    int ok = DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, link,
                             MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &bytes, NULL);
    CloseHandle(file);
    char *result = NULL;
    size_t header = offsetof(struct symlink_data, names);
    if (!ok || bytes < header || link->tag != IO_REPARSE_TAG_SYMLINK ||
        (link->offset | link->name_len) % sizeof(WCHAR) ||
        header + link->offset + link->name_len > bytes)
        goto out;
    const WCHAR *name = link->names + link->offset / sizeof(WCHAR);
    int units = link->name_len / sizeof(WCHAR);
    int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, units, NULL, 0, NULL, NULL);
    if (!len)
        goto out;
    char *target = xmalloc((size_t)len + 1);
    WideCharToMultiByte(CP_UTF8, 0, name, units, target, len, NULL, NULL);
    target[len] = '\0';
    if (link->flags & SYMLINK_FLAG_RELATIVE) {
        const char *base = path;
        for (const char *p = path; *p; p++)
            if (*p == '/' || *p == '\\')
                base = p + 1;
        result = xasprintf("%.*s%s", (int)(base - path), path, target);
    } else if (strncmp(target, "\\??\\UNC\\", 8) == 0) {
        result = xasprintf("//%s", target + 8);
    } else if (strncmp(target, "\\??\\", 4) == 0 && path_absolute(target + 4)) {
        result = xstrdup(target + 4);
    } else if (path_absolute(target)) {
        result = xstrdup(target);
    }
    free(target);
out:
    free(link);
    if (!result)
        errno = EIO;
    return result;
}

char *fs_resolve_link_target(const char *path)
{
    char *current = xstrdup(path);
    for (int hop = 0; hop < 32; hop++) {
        for (char *p = current; *p; p++)
            if (*p == '\\')
                *p = '/';
        DWORD attrs = GetFileAttributesA(current);
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            return current;
        int is_link = 1;
        char *next = read_link(current, &is_link);
        if (!is_link)
            return current;
        free(current);
        if (!next)
            return NULL;
        current = next;
    }
    free(current);
    errno = ELOOP;
    return NULL;
}

static char *executable(const char *path)
{
    size_t len = strlen(path);
    int has_ext = len >= 4 &&
                  (_stricmp(path + len - 4, ".exe") == 0 || _stricmp(path + len - 4, ".com") == 0);
    char *candidate = xasprintf("%s%s", path, has_ext ? "" : ".exe");
    if (fs_check_regular(candidate) == 0)
        return candidate;
    free(candidate);
    return NULL;
}

char *fs_which(const char *name)
{
    if (!name || !*name)
        return NULL;
    if (strpbrk(name, "/\\"))
        return executable(name);
    char *paths = xstrdup(getenv("PATH"));
    if (!paths)
        return NULL;
    char *found = NULL;
    char *save;
    for (char *dir = strtok_r(paths, ";", &save); dir; dir = strtok_r(NULL, ";", &save)) {
        if (!path_absolute(dir))
            continue;
        char *path = path_join(dir, name);
        found = executable(path);
        free(path);
        if (found)
            break;
    }
    free(paths);
    return found;
}

static void random_suffix(char *path)
{
    char *suffix = path + strlen(path) - 6;
    unsigned char bytes[6];
    random_bytes(bytes, sizeof(bytes));
    for (size_t i = 0; i < sizeof(bytes); i++)
        suffix[i] = "abcdefghijklmnopqrstuvwxyz0123456789"[bytes[i] % 36];
}

int win_mkstemp(char *path, int private_file)
{
    int flags = O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC;
    for (int attempt = 0; attempt < 100; attempt++) {
        random_suffix(path);
        int fd = private_file ? fs_open_private(path, flags) : open(path, flags, 0666);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    return -1;
}

char *mkdtemp(char *path)
{
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security),
                                    .lpSecurityDescriptor = private_descriptor()};
    if (!security.lpSecurityDescriptor) {
        errno = EACCES;
        return NULL;
    }
    char *created = NULL;
    for (int attempt = 0; attempt < 100; attempt++) {
        random_suffix(path);
        if (CreateDirectoryA(path, &security)) {
            created = path;
            break;
        }
        errno = GetLastError() == ERROR_ALREADY_EXISTS ? EEXIST : EACCES;
        if (errno != EEXIST)
            break;
    }
    LocalFree(security.lpSecurityDescriptor);
    return created;
}

ssize_t getline(char **line, size_t *capacity, FILE *file)
{
    size_t len = 0;
    int c;
    while ((c = fgetc(file)) != EOF) {
        if (len + 1 >= *capacity) {
            *capacity = *capacity ? *capacity * 2 : 256;
            *line = xrealloc(*line, *capacity);
        }
        (*line)[len++] = (char)c;
        if (c == '\n')
            break;
    }
    if (!len)
        return -1;
    (*line)[len] = '\0';
    return (ssize_t)len;
}

/* A drainer can be appending to the same spool concurrently. ReOpenFile gives the reader
 * an independent file position, unlike DuplicateHandle or lseek followed by read. */
ssize_t pread(int fd, void *data, size_t len, off_t offset)
{
    HANDLE reader = ReOpenFile((HANDLE)_get_osfhandle(fd), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (reader == INVALID_HANDLE_VALUE) {
        errno = EIO;
        return -1;
    }
    LARGE_INTEGER pos = {.QuadPart = offset};
    DWORD count = 0;
    int ok = SetFilePointerEx(reader, pos, NULL, FILE_BEGIN) &&
             ReadFile(reader, data, (DWORD)len, &count, NULL);
    CloseHandle(reader);
    if (!ok) {
        errno = EIO;
        return -1;
    }
    return count;
}

int fd_wait_readable(int fd, int timeout_ms)
{
    HANDLE pipe = (HANDLE)_get_osfhandle(fd);
    if (pipe == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (GetFileType(pipe) != FILE_TYPE_PIPE)
        return 1;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD available;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL)) {
            if (GetLastError() == ERROR_BROKEN_PIPE)
                return 1;
            errno = EIO;
            return -1;
        }
        if (available)
            return 1;
        if (timeout_ms >= 0 && GetTickCount64() - start >= (DWORD)timeout_ms)
            return 0;
        Sleep(5);
    }
}
