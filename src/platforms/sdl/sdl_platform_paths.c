#include "../platforms_paths.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#elif defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

void platform_user_data_path(char* out, size_t out_size)
{
    char* path = SDL_GetPrefPath("Pireneus", "Engine");
    SDL_snprintf(out, out_size, "%s", path ? path : "");
    SDL_free(path);
}

void platform_documents_path(char* out, size_t out_size)
{
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    SDL_snprintf(out, out_size, "%sPireneus Projects/", documents ? documents : "");
    SDL_CreateDirectory(out);
}

// SDL calls its dialog callbacks from another thread on some platforms : the result is parked here
// and delivered from the main loop (see platform_pump_dialogs()).
typedef struct
{
    FileDialogCallback callback;
    void* user_data;
    char** paths;
    int count;
    int ready;
} PendingDialog;

static PendingDialog pending;
static SDL_Mutex* pending_mutex;

static void SDLCALL on_dialog_result(void* user_data, const char* const* file_list, int filter)
{
    (void)user_data;
    (void)filter;

    SDL_LockMutex(pending_mutex);

    pending.count = 0;
    pending.paths = NULL;

    if (file_list)
    {
        int count = 0;

        while (file_list[count])
        {
            count++;
        }

        if (count > 0)
        {
            pending.paths = SDL_malloc(sizeof(char*) * (size_t)count);

            for (int i = 0; i < count; i++)
            {
                pending.paths[i] = SDL_strdup(file_list[i]);
            }

            pending.count = count;
        }
    }

    pending.ready = 1;

    SDL_UnlockMutex(pending_mutex);
}

void platform_pump_dialogs(void)
{
    if (!pending_mutex)
    {
        return;
    }

    SDL_LockMutex(pending_mutex);

    if (!pending.ready)
    {
        SDL_UnlockMutex(pending_mutex);
        return;
    }

    PendingDialog result = pending;
    SDL_zero(pending);

    SDL_UnlockMutex(pending_mutex);

    if (result.callback)
    {
        result.callback(result.user_data, result.count ? (const char* const*)result.paths : NULL, result.count);
    }

    for (int i = 0; i < result.count; i++)
    {
        SDL_free(result.paths[i]);
    }

    SDL_free(result.paths);
}

static void prepare(FileDialogCallback callback, void* user_data)
{
    if (!pending_mutex)
    {
        pending_mutex = SDL_CreateMutex();
    }

    SDL_LockMutex(pending_mutex);
    SDL_zero(pending);
    pending.callback = callback;
    pending.user_data = user_data;
    SDL_UnlockMutex(pending_mutex);
}

extern SDL_Window* window;

void platform_show_open_files_dialog(FileDialogCallback callback, void* user_data, const char* filter)
{
    prepare(callback, user_data);

    static char name[128];
    static char pattern[256];
    static SDL_DialogFileFilter filters[2];
    int filter_count = 0;

    if (filter)
    {
        const char* separator = SDL_strchr(filter, '|');

        if (separator)
        {
            SDL_snprintf(name, sizeof(name), "%.*s", (int)(separator - filter), filter);
            SDL_snprintf(pattern, sizeof(pattern), "%s", separator + 1);
            filters[0].name = name;
            filters[0].pattern = pattern;
            filter_count = 1;
        }
    }

    filters[filter_count].name = "All files";
    filters[filter_count].pattern = "*";
    filter_count++;

    SDL_ShowOpenFileDialog(on_dialog_result, NULL, window, filters, filter_count, NULL, true);
}

void platform_show_open_folder_dialog(FileDialogCallback callback, void* user_data)
{
    prepare(callback, user_data);
    SDL_ShowOpenFolderDialog(on_dialog_result, NULL, window, NULL, false);
}

#if defined(__linux__)

// The freedesktop.org Trash specification (https://specifications.freedesktop.org/trash-spec/), used by
// every Linux desktop (KDE Plasma, the SteamOS desktop mode, GNOME...) : the file is moved into
// <trash>/files/<name>, next to a <trash>/info/<name>.trashinfo saying where it came from and when.

// Writes the .trashinfo file, created exclusively : fails if NAME is already taken in this trash.
static int write_trash_info(const char* trash, const char* name, const char* absolute)
{
    char info_path[PATH_MAX];
    SDL_snprintf(info_path, sizeof(info_path), "%s/info/%s.trashinfo", trash, name);

    int fd = open(info_path, O_WRONLY | O_CREAT | O_EXCL, 0600);

    if (fd < 0)
    {
        return 0;
    }

    // Path is percent-encoded like a URL path, keeping the unreserved characters and '/'.
    char encoded[PATH_MAX * 3];
    size_t n = 0;

    for (const unsigned char* c = (const unsigned char*)absolute; *c && n + 4 < sizeof(encoded); c++)
    {
        if (SDL_isalnum(*c) || SDL_strchr("/-_.~", *c))
        {
            encoded[n++] = (char)*c;
        }
        else
        {
            n += (size_t)SDL_snprintf(encoded + n, 4, "%%%02X", *c);
        }
    }

    encoded[n] = '\0';

    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);

    char content[PATH_MAX * 3 + 128];
    int length = SDL_snprintf(content, sizeof(content), "[Trash Info]\nPath=%s\nDeletionDate=%04d-%02d-%02dT%02d:%02d:%02d\n",
                              encoded, local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);

    int written = length > 0 && write(fd, content, (size_t)length) == length;
    close(fd);

    if (!written)
    {
        unlink(info_path);
    }

    return written;
}

// Moves ABSOLUTE into the trash directory TRASH (created if needed). errno is kept from rename() on
// failure, so that the caller can tell a trash on another file system (EXDEV).
static int move_to_trash_directory(const char* trash, const char* absolute)
{
    char files[PATH_MAX];
    char info[PATH_MAX];
    SDL_snprintf(files, sizeof(files), "%s/files", trash);
    SDL_snprintf(info, sizeof(info), "%s/info", trash);

    if (!SDL_CreateDirectory(files) || !SDL_CreateDirectory(info))
    {
        errno = EACCES;
        return 0;
    }

    const char* base = SDL_strrchr(absolute, '/');
    base = base ? base + 1 : absolute;

    // "name", then "name.2", "name.3"... until an info file can be claimed.
    for (int attempt = 1; attempt < 1000; attempt++)
    {
        char name[NAME_MAX + 1];

        if (attempt == 1)
        {
            SDL_snprintf(name, sizeof(name), "%s", base);
        }
        else
        {
            SDL_snprintf(name, sizeof(name), "%s.%d", base, attempt);
        }

        if (!write_trash_info(trash, name, absolute))
        {
            if (errno == EEXIST)
            {
                continue;
            }

            return 0;
        }

        char destination[PATH_MAX];
        SDL_snprintf(destination, sizeof(destination), "%s/%s", files, name);

        if (rename(absolute, destination) == 0)
        {
            return 1;
        }

        int error = errno;
        char info_path[PATH_MAX];
        SDL_snprintf(info_path, sizeof(info_path), "%s/%s.trashinfo", info, name);
        unlink(info_path);
        errno = error;
        return 0;
    }

    return 0;
}

int platform_move_to_trash(const char* path)
{
    char absolute[PATH_MAX];

    if (!realpath(path, absolute))
    {
        return 0;
    }

    // The home trash : $XDG_DATA_HOME/Trash, ~/.local/share/Trash by default.
    char trash[PATH_MAX];
    const char* data_home = SDL_getenv("XDG_DATA_HOME");
    const char* home = SDL_getenv("HOME");

    if (data_home && data_home[0] == '/')
    {
        SDL_snprintf(trash, sizeof(trash), "%s/Trash", data_home);
    }
    else if (home)
    {
        SDL_snprintf(trash, sizeof(trash), "%s/.local/share/Trash", home);
    }
    else
    {
        return 0;
    }

    if (move_to_trash_directory(trash, absolute))
    {
        return 1;
    }

    if (errno != EXDEV)
    {
        return 0;
    }

    // On another file system (a second disk, an SD card on the Steam Deck) : that volume's own
    // $topdir/.Trash-$uid, $topdir being the highest directory still on the same device.
    struct stat file_stat;

    if (stat(absolute, &file_stat) != 0)
    {
        return 0;
    }

    char top[PATH_MAX];
    SDL_snprintf(top, sizeof(top), "%s", absolute);

    for (;;)
    {
        char* separator = SDL_strrchr(top, '/');

        if (!separator)
        {
            return 0;
        }

        char parent[PATH_MAX];
        SDL_snprintf(parent, sizeof(parent), "%.*s", separator == top ? 1 : (int)(separator - top), top);

        struct stat parent_stat;

        if (stat(parent, &parent_stat) != 0 || parent_stat.st_dev != file_stat.st_dev)
        {
            break;
        }

        SDL_snprintf(top, sizeof(top), "%s", parent);

        if (SDL_strcmp(top, "/") == 0)
        {
            break;
        }
    }

    SDL_snprintf(trash, sizeof(trash), "%s/.Trash-%u", SDL_strcmp(top, "/") == 0 ? "" : top, (unsigned)getuid());
    return move_to_trash_directory(trash, absolute);
}

#elif !defined(__APPLE__) // macOS : src/platforms/apple/apple_platform.m (NSFileManager)

int platform_move_to_trash(const char* path)
{
#ifdef _WIN32
    // The shell's API takes a double-null-terminated list of backslashed paths.
    wchar_t wide[1024];
    int length = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1022);

    if (length <= 0)
    {
        return 0;
    }

    for (wchar_t* c = wide; *c; c++)
    {
        if (*c == L'/')
        {
            *c = L'\\';
        }
    }

    wide[length] = 0;

    SHFILEOPSTRUCTW operation;
    SDL_zero(operation);
    operation.wFunc = FO_DELETE;
    operation.pFrom = wide;
    operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;

    return SHFileOperationW(&operation) == 0 && !operation.fAnyOperationsAborted;
#else
    return SDL_RemovePath(path);
#endif
}

#endif
