#include "startup.h"
#if SNESRECOMP_SDL_CONSOLE
/* Keep SDK output streams intact. Console hosts cannot tee through pipes. */
#include <stdio.h>
void SnesDesktopStartupLogging(const char *application_id, const char *env_prefix) {
    (void)env_prefix;
    fprintf(stderr, "[%s] Starting console host\n", application_id);
}
void SnesDesktopFinishLogging(void) { fflush(stdout); fflush(stderr); }
#else
#include "host_paths.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

/* A launcher can inherit pipes without the player deliberately redirecting
 * a terminal. Keep its output usable and retain the same text in the local
 * session file. Only redirected streams need a small forwarding pipe; normal
 * GUI launches still write the file directly. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#define startup_read _read
#define startup_write _write
#define startup_close _close
#define startup_dup _dup
#define startup_dup2 _dup2
#define startup_fileno _fileno
#else
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#define startup_read read
#define startup_write write
#define startup_close close
#define startup_dup dup
#define startup_dup2 dup2
#define startup_fileno fileno
#endif

typedef struct StartupOutput {
  FILE *stream;
  int target, input, original, saved, log;
#ifdef _WIN32
  HANDLE thread;
#else
  pthread_t thread;
#endif
} StartupOutput;
static StartupOutput startup_outputs[2];
static unsigned startup_output_count;

static int startup_write_all(int fd, const char *data, unsigned size) {
  while (size) {
    int written = (int)startup_write(fd, data, size);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) return 0;
    data += written;
    size -= (unsigned)written;
  }
  return 1;
}

#ifdef _WIN32
static unsigned __stdcall startup_output_worker(void *argument) {
#else
static void *startup_output_worker(void *argument) {
  /* A closed parent pipe must not terminate the game while its local log
   * remains usable. The mask is confined to this forwarding thread. */
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &signals, NULL);
#endif
  StartupOutput *output = argument;
  char bytes[4096];
  for (;;) {
    int size = (int)startup_read(output->input, bytes, sizeof(bytes));
    if (size < 0 && errno == EINTR) continue;
    if (size <= 0) break;
    if (output->log >= 0 && !startup_write_all(output->log, bytes, (unsigned)size)) {
      static const char warning[] = "[logging] session log write failed\n";
      if (output->original >= 0)
        startup_write_all(output->original, warning, sizeof(warning)-1);
      startup_close(output->log);
      output->log = -1;
    }
    if (output->original >= 0 && !startup_write_all(output->original, bytes, (unsigned)size)) {
      startup_close(output->original);
      output->original = -1;
    }
  }
  startup_close(output->input);
  if (output->original >= 0) startup_close(output->original);
  if (output->log >= 0) startup_close(output->log);
  return 0;
}

static void startup_output_join(StartupOutput *output) {
#ifdef _WIN32
  WaitForSingleObject(output->thread, INFINITE);
  CloseHandle(output->thread);
#else
  pthread_join(output->thread, NULL);
#endif
}
void SnesDesktopFinishLogging(void) {
  for (unsigned i = 0; i < startup_output_count; ++i) fflush(startup_outputs[i].stream);
  /* Restore both parent streams before draining. A relaunched process must
   * never inherit a forwarding pipe whose reader belongs to this process. */
  for (unsigned i = 0; i < startup_output_count; ++i) {
    StartupOutput *output = &startup_outputs[i];
    if (startup_dup2(output->saved, output->target) < 0) startup_close(output->target);
    startup_close(output->saved);
  }
  for (unsigned i = 0; i < startup_output_count; ++i) startup_output_join(&startup_outputs[i]);
  startup_output_count = 0;
}
static int startup_private_fd(int fd) {
  if (fd < 0) return 0;
#ifdef _WIN32
  return SetHandleInformation((HANDLE)_get_osfhandle(fd), HANDLE_FLAG_INHERIT, 0) != 0;
#else
  int flags = fcntl(fd, F_GETFD);
  return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
#endif
}
static int startup_output_tee(FILE *stream, int log) {
  if (startup_output_count == 2) return 0;
  int descriptors[2];
#ifdef _WIN32
  if (_pipe(descriptors, 4096, _O_BINARY | _O_NOINHERIT)) return 0;
#else
  if (pipe(descriptors)) return 0;
#endif
  StartupOutput *output = &startup_outputs[startup_output_count];
  *output = (StartupOutput){.stream=stream, .target=startup_fileno(stream),
      .input=descriptors[0], .original=-1, .saved=-1, .log=-1};
  fflush(stream);
  output->original = startup_dup(output->target);
  output->saved = startup_dup(output->target);
  output->log = startup_dup(log);
  int started = 0;
  if (startup_private_fd(output->original) && startup_private_fd(output->saved) &&
      startup_private_fd(output->log) && startup_private_fd(descriptors[0]) &&
      startup_private_fd(descriptors[1])) {
#ifdef _WIN32
    output->thread = (HANDLE)_beginthreadex(NULL, 0, startup_output_worker, output, 0, NULL);
    started = output->thread != NULL;
#else
    started = pthread_create(&output->thread, NULL, startup_output_worker, output) == 0;
#endif
  }
  int installed = started && startup_dup2(descriptors[1], output->target) >= 0;
  startup_close(descriptors[1]);
  if (!installed) {
    if (started) startup_output_join(output);
    else {
      startup_close(output->input);
      if (output->original >= 0) startup_close(output->original);
      if (output->log >= 0) startup_close(output->log);
    }
    if (output->saved >= 0) startup_close(output->saved);
    return 0;
  }
  if (!startup_output_count) atexit(SnesDesktopFinishLogging);
  ++startup_output_count;
  return 1;
}

#define SESSION_LOG_RETENTION_SECONDS (7 * 24 * 60 * 60)

/* Only engine session filenames are eligible; replay histories are separate. */
static unsigned long session_log_pid(const char *name) {
  size_t n = strlen(name);
  if (n < 29 || n > 48 || strncmp(name, "session-", 8) ||
      strcmp(name + n - 4, ".log") || name[16] != '-' || name[23] != '-') return 0;
  for (size_t i = 8; i < n - 4; ++i) {
    if (i == 16 || i == 23) continue;
    if (name[i] < '0' || name[i] > '9') return 0;
  }
  char *end;
  unsigned long pid = strtoul(name + 24, &end, 10);
  return end == name + n - 4 ? pid : 0;
}

static int console_override(const char *prefix, int fallback) {
  const char *value = getenv("SNESRECOMP_LOG_CONSOLE");
  char key[128];
  if (prefix && *prefix && snprintf(key, sizeof(key), "%s_LOG_CONSOLE", prefix) < (int)sizeof(key)) {
    const char *legacy = getenv(key);
    if (legacy && *legacy) value = legacy;
  }
  return value && *value ? *value != '0' : fallback;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#include <io.h>
#include <fcntl.h>

static int redirected(FILE *stream, DWORD id) {
  DWORD type = GetFileType(GetStdHandle(id));
  return _fileno(stream) >= 0 && (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE);
}
static void prune_logs(const wchar_t *folder) {
  wchar_t pattern[32768], path[32768];
  if (swprintf(pattern, 32768, L"%ls\\session-*.log", folder) < 0) return;
  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW(pattern, &entry);
  if (search == INVALID_HANDLE_VALUE) return;
  FILETIME clock; GetSystemTimeAsFileTime(&clock);
  ULARGE_INTEGER now = {.LowPart = clock.dwLowDateTime, .HighPart = clock.dwHighDateTime};
  do {
    if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
    char name[64];
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.cFileName, -1,
                             name, sizeof(name), NULL, NULL)) continue;
    unsigned long pid = session_log_pid(name);
    ULARGE_INTEGER written = {.LowPart = entry.ftLastWriteTime.dwLowDateTime,
                              .HighPart = entry.ftLastWriteTime.dwHighDateTime};
    if (!pid || now.QuadPart <= written.QuadPart ||
        now.QuadPart - written.QuadPart <= (ULONGLONG)SESSION_LOG_RETENTION_SECONDS * 10000000) continue;
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (process) {
      DWORD state = WaitForSingleObject(process, 0); CloseHandle(process);
      if (state != WAIT_OBJECT_0) continue;
    } else if (GetLastError() != ERROR_INVALID_PARAMETER) continue;
    int n = swprintf(path, 32768, L"%ls\\%ls", folder, entry.cFileName);
    if (n >= 0 && n < 32768) DeleteFileW(path);
  } while (FindNextFileW(search, &entry));
  FindClose(search);
}
static int open_log(const wchar_t *root) {
  wchar_t folder[32768], path[32768];
  int n = swprintf(folder, 32768, L"%ls\\logs", root);
  if (n < 0 || n >= 32768 ||
      (!CreateDirectoryW(folder, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)) return -1;
  prune_logs(folder);
  SYSTEMTIME now; GetLocalTime(&now);
  n = swprintf(path, 32768, L"%ls\\session-%04u%02u%02u-%02u%02u%02u-%lu.log", folder,
      now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
      (unsigned long)GetCurrentProcessId());
  if (n < 0 || n >= 32768) return -1;
  /* stdout and stderr share this file, and _O_APPEND seeks and then writes: two threads could seek to
   * the same place and one overwrite the other. With append access alone Windows places each write. */
  HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return -1;
  int fd = _open_osfhandle((intptr_t)file, _O_WRONLY | _O_BINARY);
  if (fd < 0) CloseHandle(file);
  return fd;
}
/* A data_dir title's logging.ini and logs/ are its own, in its writable
 * folder (host_paths.h), never shared with another executable beside it. */
static int title_log_root(wchar_t *root, size_t capacity) {
#if defined(SNESRECOMP_TITLE_DATA_DIR)
  static const char data_dir[] = SNESRECOMP_TITLE_DATA_DIR;
  size_t at = wcslen(root);
  if (at + 1 + sizeof(data_dir) >= capacity) return 0;
  root[at++] = L'\\';
  for (size_t i = 0; data_dir[i]; ++i) root[at++] = (wchar_t)(unsigned char)data_dir[i];
  root[at] = 0;
#else
  (void)root; (void)capacity;
#endif
  return 1;
}
void SnesDesktopStartupLogging(const char *application_id, const char *env_prefix) {
  wchar_t root[32768], config[32768];
  DWORD n = GetModuleFileNameW(NULL, root, 32768);
  if (!n || n >= 32768) return;
  wchar_t *slash = wcsrchr(root, L'\\');
  if (!slash) return;
  *slash = 0;
  if (!title_log_root(root, 32768)) return;
  int count = swprintf(config, 32768, L"%ls\\logging.ini", root);
  if (count < 0 || count >= 32768) return;
  /* --data-dir: logs go there, and a logging.ini there beats the shipped one. */
  const char *data = snesrecomp_data_dir();
  if (data) {
    wchar_t user_config[32768];
    if (MultiByteToWideChar(CP_UTF8, 0, data, -1, root, 32768) <= 0) return;
    size_t len = wcslen(root);
    while (len > 3 && (root[len - 1] == L'\\' || root[len - 1] == L'/')) root[--len] = 0;
    if (!title_log_root(root, 32768)) return;
    count = swprintf(user_config, 32768, L"%ls\\logging.ini", root);
    if (count < 0 || count >= 32768) return;
    if (GetFileAttributesW(user_config) != INVALID_FILE_ATTRIBUTES) wcscpy(config, user_config);
  }
#if defined(SNESRECOMP_TITLE_DATA_DIR)
  /* If it cannot be made, open_log fails below and the session is logged
   * under <temp>/<application id>: the host then refuses to start, and
   * that refusal must be on record. */
  (void)CreateDirectoryW(root, NULL);
#endif
  int console = console_override(env_prefix,
      GetPrivateProfileIntW(L"Logging", L"Console", 0, config) != 0);
  int out = redirected(stdout, STD_OUTPUT_HANDLE), err = redirected(stderr, STD_ERROR_HANDLE);
  if (console && (GetConsoleWindow() || AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole())) {
    if (!out) freopen("CONOUT$", "w", stdout);
    if (!err) freopen("CONOUT$", "w", stderr);
    freopen("CONIN$", "r", stdin);
  } else if (!console) {
    int fd = open_log(root);
    if (fd < 0) {
      wchar_t id[256];
      DWORD size = GetTempPathW(32768, root);
      int length = MultiByteToWideChar(CP_UTF8, 0, application_id, -1, id, 256);
      if (size && size < 32768 && length > 0 && size + length < 32768) {
        wcscat(root, id);
        if (CreateDirectoryW(root, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) fd = open_log(root);
      }
    }
    if (fd >= 0) {
      if (!out) { freopen("NUL", "w", stdout); _dup2(fd, _fileno(stdout)); }
      else if (!startup_output_tee(stdout, fd)) {
        static const char warning[] = "[logging] stdout forwarding unavailable\n";
        _write(fd, warning, sizeof(warning)-1);
      }
      if (!err) { freopen("NUL", "w", stderr); _dup2(fd, _fileno(stderr)); }
      else if (!startup_output_tee(stderr, fd)) {
        static const char warning[] = "[logging] stderr forwarding unavailable\n";
        _write(fd, warning, sizeof(warning)-1);
      }
      _close(fd);
    }
  }
  setvbuf(stdout, NULL, _IONBF, 0); setvbuf(stderr, NULL, _IONBF, 0);
  fprintf(stderr, "[%s] session pid=%lu; console=%s\n", application_id,
      (unsigned long)GetCurrentProcessId(), console ? "enabled" : "off");
}
#else
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int redirected(int fd) {
  struct stat st;
  return fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode));
}
static int console_requested(const char *prefix) {
  char ini[1024], line[256];
  int result = 0;
  if (snesrecomp_exe_dir_path("logging.ini", ini, sizeof(ini))) {
    FILE *f = fopen(ini, "r");
    /* --data-dir without its own logging.ini: the shipped one applies. */
    if (!f && snesrecomp_data_dir() &&
        snesrecomp_shipped_path("logging.ini", ini, sizeof(ini)))
      f = fopen(ini, "r");
    while (f && fgets(line, sizeof(line), f)) {
      char *p = line;
      while (isspace((unsigned char)*p)) ++p;
      if (strncmp(p, "Console", 7)) continue;
      p += 7; while (isspace((unsigned char)*p)) ++p;
      if (*p++ != '=') continue;
      while (isspace((unsigned char)*p)) ++p;
      result = *p && *p != '0';
    }
    if (f) fclose(f);
  }
  return console_override(prefix, result);
}
static int make_dirs(char *path) {
  for (char *p = path + 1; *p; ++p) {
    if (*p != '/') continue;
    *p = 0;
    int bad = mkdir(path, 0755) != 0 && errno != EEXIST;
    *p = '/';
    if (bad) return -1;
  }
  return mkdir(path, 0755) != 0 && errno != EEXIST ? -1 : 0;
}
static void prune_logs(const char *folder) {
  DIR *directory = opendir(folder);
  if (!directory) return;
  struct dirent *entry;
  time_t now = time(NULL);
  while ((entry = readdir(directory))) {
    unsigned long pid = session_log_pid(entry->d_name);
    if (!pid || pid > INT_MAX) continue;
    char path[1400]; struct stat info;
    int n = snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name);
    if (n < 0 || n >= (int)sizeof(path) || lstat(path, &info) || !S_ISREG(info.st_mode) ||
        difftime(now, info.st_mtime) <= SESSION_LOG_RETENTION_SECONDS) continue;
    if (!kill((pid_t)pid, 0) || errno != ESRCH) continue;
    unlink(path);
  }
  closedir(directory);
}
static int open_log(const char *folder, char *path, size_t capacity) {
  char directory[1200], stamp[32] = "unknown-time";
  if (snprintf(directory, sizeof(directory), "%s", folder) >= (int)sizeof(directory) || make_dirs(directory)) return -1;
  prune_logs(directory);
  time_t now = time(NULL); struct tm *t = localtime(&now);
  if (t) strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", t);
  if (snprintf(path, capacity, "%s/session-%s-%ld.log", folder, stamp, (long)getpid()) >= (int)capacity) return -1;
  return open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_APPEND, 0644);
}
void SnesDesktopStartupLogging(const char *application_id, const char *env_prefix) {
  int console = console_requested(env_prefix);
  int out = redirected(STDOUT_FILENO), err = redirected(STDERR_FILENO);
  if (!console) {
    char folder[1200], path[1400];
    int fd = -1;
    if (snesrecomp_exe_dir_path("logs", folder, sizeof(folder))) fd = open_log(folder, path, sizeof(path));
    if (fd < 0) {
      const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
      int n = state && *state ? snprintf(folder, sizeof(folder), "%s/%s/logs", state, application_id)
          : home && *home ? snprintf(folder, sizeof(folder), "%s/.local/state/%s/logs", home, application_id) : -1;
      if (n >= 0 && n < (int)sizeof(folder)) fd = open_log(folder, path, sizeof(path));
    }
    if (fd < 0) {
      const char *temp = getenv("TMPDIR");
      if (!temp || !*temp) temp = "/tmp";
      int n = snprintf(folder, sizeof(folder), "%s/%s", temp, application_id);
      if (n >= 0 && n < (int)sizeof(folder)) fd = open_log(folder, path, sizeof(path));
    }
    if (fd >= 0) {
      if (!err && isatty(STDERR_FILENO)) fprintf(stderr, "[%s] logging to %s\n", application_id, path);
      fflush(stdout); fflush(stderr);
      if (!out) dup2(fd, STDOUT_FILENO);
      else if (!startup_output_tee(stdout, fd)) {
        static const char warning[] = "[logging] stdout forwarding unavailable\n";
        write(fd, warning, sizeof(warning)-1);
      }
      if (!err) dup2(fd, STDERR_FILENO);
      else if (!startup_output_tee(stderr, fd)) {
        static const char warning[] = "[logging] stderr forwarding unavailable\n";
        write(fd, warning, sizeof(warning)-1);
      }
      close(fd);
    }
  }
  setvbuf(stdout, NULL, _IONBF, 0); setvbuf(stderr, NULL, _IONBF, 0);
  fprintf(stderr, "[%s] session pid=%ld; console=%s\n", application_id, (long)getpid(), console ? "enabled" : "off");
}
#endif

#endif
