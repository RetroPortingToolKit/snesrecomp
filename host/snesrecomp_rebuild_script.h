/* The batch script a Windows setup host leaves behind to rebuild the game once
 * its own process has exited. Plain C and no Windows calls, so the script is
 * tested without a setup pack (tests/test_windows_rebuild_script.py). */
#ifndef SNESRECOMP_REBUILD_SCRIPT_H
#define SNESRECOMP_REBUILD_SCRIPT_H

#include <stdio.h>

typedef struct SnesrecompRebuildScript {
    unsigned long parent_pid;
    const char *cmake, *build_dir, *exe, *root, *target, *display;
    const char *pack; /* toolchain root, or "" */
} SnesrecompRebuildScript;

static void snesrecomp_bat_set(FILE* f, const char* name, const char* value) {
    fprintf(f, "set \"%s=", name);
    for (const char* p = value; *p; ++p) {
        if (*p == '%')
            fputc('%', f);
        fputc(*p, f);
    }
    fprintf(f, "\"\r\n");
}

static void snesrecomp_write_rebuild_script(FILE* f,
                                            const SnesrecompRebuildScript* s) {
    fprintf(f, "@echo off\r\n");
    fprintf(f, "setlocal EnableExtensions\r\n");
    fprintf(f, "set \"PARENT_PID=%lu\"\r\n", s->parent_pid);
    snesrecomp_bat_set(f, "CMAKE", s->cmake);
    snesrecomp_bat_set(f, "BUILD_DIR", s->build_dir);
    snesrecomp_bat_set(f, "EXE", s->exe);
    snesrecomp_bat_set(f, "ROOT", s->root);
    snesrecomp_bat_set(f, "TARGET", s->target);
    snesrecomp_bat_set(f, "DISPLAY", s->display);
    snesrecomp_bat_set(f, "PACK", s->pack);
    fputs("title %DISPLAY% - rebuilding\r\n"
          "set \"LOG=%BUILD_DIR%\\snesrecomp_rebuild.log\"\r\n"
          "echo Waiting for %DISPLAY% to exit...\r\n"
          ":waitloop\r\n"
          "tasklist /FI \"PID eq %PARENT_PID%\" 2>NUL | "
          "findstr /I \"%PARENT_PID%\" >NUL\r\n"
          "if not errorlevel 1 (\r\n"
          "  ping -n 2 127.0.0.1 >NUL\r\n"
          "  goto waitloop\r\n"
          ")\r\n"
          /* The settings the pack's env.bat makes, set here instead of calling
           * it: cmake-clang-v1 1.0.14 ships it with LF line endings and a
           * non-ASCII comment, and on a UTF-8 console cmd loses its place in
           * such a file and ends the CALLER, so nothing was built. */
          "if \"%PACK%\"==\"\" goto envready\r\n"
          "set \"PATH=%PACK%\\python;%PACK%\\bin;%PATH%\"\r\n"
          "set \"CC=%PACK%\\bin\\clang.exe\"\r\n"
          "set \"CXX=%PACK%\\bin\\clang++.exe\"\r\n"
          "set \"AR=%PACK%\\bin\\llvm-ar.exe\"\r\n"
          "set \"RANLIB=%PACK%\\bin\\llvm-ranlib.exe\"\r\n"
          "set \"RETCOMM_TOOLCHAIN_DIR=%PACK%\"\r\n"
          "set \"RETCOMM_PYTHON=%PACK%\\python\\python.exe\"\r\n"
          "set \"PYTHONHOME=\"\r\n"
          "set \"PYTHONPATH=\"\r\n"
          "set \"PYTHONNOUSERSITE=1\"\r\n"
          "if exist \"%PACK%\\deps\\include\\zlib.h\" "
          "set \"ZLIB_ROOT=%PACK%\\deps\"\r\n"
          "if exist \"%PACK%\\deps\\lib\\cmake\\SDL3\\SDL3Config.cmake\" "
          "set \"SDL3_DIR=%PACK%\\deps\\lib\\cmake\\SDL3\"\r\n"
          "if exist \"%PACK%\\deps\\lib\\cmake\\SDL3\\SDL3-config.cmake\" "
          "set \"SDL3_DIR=%PACK%\\deps\\lib\\cmake\\SDL3\"\r\n"
          ":envready\r\n"
          "cd /d \"%ROOT%\"\r\n"
          /* A setup zip ships no build tree: configure on first rebuild. */
          "if exist \"%BUILD_DIR%\\CMakeCache.txt\" goto build\r\n"
          "echo Configuring...\r\n"
          /* Redirected, never piped: a pipe replaces cmake's exit code with
           * the reader's, so a failed build went on to start the old game, and
           * Wine's PowerShell stub never reads its input, so the build hung. */
          "\"%CMAKE%\" -S \"%ROOT%\" -B \"%BUILD_DIR%\" -G Ninja "
          "-DCMAKE_BUILD_TYPE=Release >>\"%LOG%\" 2>&1\r\n"
          "if not \"%ERRORLEVEL%\"==\"0\" goto failed\r\n"
          ":build\r\n"
          "echo Building. This can take several minutes. Log: %LOG%\r\n"
          "\"%CMAKE%\" --build \"%BUILD_DIR%\" --parallel "
          "--target \"%TARGET%\" >>\"%LOG%\" 2>&1\r\n"
          "if not \"%ERRORLEVEL%\"==\"0\" goto failed\r\n"
          "echo Starting %DISPLAY%...\r\n"
          "start \"\" /D \"%ROOT%\" \"%EXE%\" --launcher\r\n"
          "endlocal\r\n"
          "exit /b 0\r\n"
          ":failed\r\n"
          "type \"%LOG%\"\r\n"
          "echo.\r\n"
          "echo Build failed. The errors are above and in %LOG%\r\n"
          "pause\r\n"
          "exit /b 1\r\n", f);
}

#endif
