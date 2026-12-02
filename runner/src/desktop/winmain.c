#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>

/* The GUI subsystem avoids a console flash. The MinGW CRT parses argv. */
extern int main(int argc, char **argv);
int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command, int show) {
  (void)instance; (void)previous; (void)command; (void)show;
  return main(__argc, __argv);
}
#endif
