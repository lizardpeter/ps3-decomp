#pragma once

#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#else
#include <cerrno>
#include <cstring>
#include <signal.h>
#include <unistd.h>
#endif

/* Starts this program again with the same command line, in place of the running one. */
[[noreturn]] inline void host_restart(char *const *arguments)
{
    std::fflush(nullptr);
#ifdef _WIN32
    (void)arguments;
    std::wstring program(32768, L'\0');
    program.resize(GetModuleFileNameW(nullptr, program.data(), static_cast<DWORD>(program.size())));
    std::wstring command = GetCommandLineW();
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    if (CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
        std::_Exit(0);
    std::fprintf(stderr, "Could not start again: Windows error %lu\n", GetLastError());
#else
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    if (arguments)
        execvp(arguments[0], arguments);
    std::fprintf(stderr, "Could not start again: %s\n", std::strerror(errno));
#endif
    std::_Exit(1);
}
