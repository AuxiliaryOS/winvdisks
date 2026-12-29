/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * COMMAND 2>&1 | kdlog: copy lines to the screen and to the kernel debugger, and keep them in the registry, where
 * the debugger can still read them (!reg querykey \REGISTRY\MACHINE\SYSTEM\wvdtest).
 * kdlog wait SECONDS: a delay that needs no network, unlike ping, which fails at once early in WinPE.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "advapi32.lib")

int main(int argc, char **argv)
{
    char line[400], out[420], name[16];
    HKEY key = NULL;
    DWORD n = 0, size = sizeof(n);

    if (argc == 3 && !strcmp(argv[1], "wait")) {
        Sleep((DWORD)atoi(argv[2]) * 1000);
        return 0;
    }
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\wvdtest", 0, NULL, REG_OPTION_VOLATILE, KEY_READ | KEY_WRITE,
                        NULL, &key, NULL))
        key = NULL;
    else if (RegQueryValueExA(key, "lines", NULL, NULL, (BYTE *)&n, &size))
        n = 0;
    while (fgets(line, sizeof(line), stdin)) {
        fputs(line, stdout);
        fflush(stdout);
        snprintf(out, sizeof(out), "wvdtest: %s", line);
        OutputDebugStringA(out);
        if (!key)
            continue;
        line[strcspn(line, "\r\n")] = 0;
        snprintf(name, sizeof(name), "%04lu", ++n);
        RegSetValueExA(key, name, 0, REG_SZ, (const BYTE *)line, (DWORD)strlen(line) + 1);
        RegSetValueExA(key, "lines", 0, REG_DWORD, (const BYTE *)&n, sizeof(n));
    }
    return 0;
}
