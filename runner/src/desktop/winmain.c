#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>

/* Keep command-line paths in the UTF-8 form used by the desktop host. */
extern int main(int argc, char **argv);
int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command, int show) {
  (void)instance; (void)previous; (void)command; (void)show;
  int argc = 0, result = 1;
  wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!wide) return result;
  char **argv = calloc((size_t)argc + 1, sizeof(*argv));
  if (!argv) { LocalFree(wide); return result; }
  for (int i = 0; i < argc; ++i) {
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, NULL, 0, NULL, NULL);
    if (!size || !(argv[i] = malloc((size_t)size)) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, argv[i], size, NULL, NULL))
      goto done;
  }
  result = main(argc, argv);
done:
  for (int i = 0; i < argc; ++i) free(argv[i]);
  free(argv);
  LocalFree(wide);
  return result;
}
#endif
