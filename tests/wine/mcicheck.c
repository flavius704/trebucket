/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * mcicheck.exe: sends each argument to mciSendString and prints one line
 * per command: "<command> => <error> <return string>". Two arguments are
 * not commands:
 *   @notify <ms>   waits that long for an MM_MCINOTIFY and prints its code
 *                  (1 successful, 2 superseded, 4 aborted, 8 failure) and
 *                  how long it took, or "none"
 *   @sleep <ms>
 *   @volume <root>  prints the volume label and serial number of <root>
 *                  ("D:\\"), or "none <error>"
 *   @exists <path>  prints 1 if <path> exists, else "0 <error>"
 * Commands with "notify" in them send it to this program's window.
 * Used by test_discs (wineIsToldAboutTheTracks) under Wine.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    return DefWindowProcA(w, m, a, b);
}

int main(int argc, char **argv)
{
    WNDCLASSA wc;
    HWND win;
    int i;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = proc;
    wc.lpszClassName = "mcicheck";
    RegisterClassA(&wc);
    win = CreateWindowA("mcicheck", "mcicheck", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "@sleep") == 0 && i + 1 < argc) {
            Sleep(atoi(argv[++i]));
        } else if (strcmp(argv[i], "@volume") == 0 && i + 1 < argc) {
            char label[MAX_PATH + 1] = "";
            DWORD serial = 0;
            const char *root = argv[++i];
            if (GetVolumeInformationA(root, label, sizeof(label), &serial, NULL, NULL, NULL, 0))
                printf("@volume %s => %s %08lX\n", root, label, (unsigned long)serial);
            else
                printf("@volume %s => none %lu\n", root, (unsigned long)GetLastError());
        } else if (strcmp(argv[i], "@exists") == 0 && i + 1 < argc) {
            const char *path = argv[++i];
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
                printf("@exists %s => 1\n", path);
            else
                printf("@exists %s => 0 %lu\n", path, (unsigned long)GetLastError());
        } else if (strcmp(argv[i], "@notify") == 0 && i + 1 < argc) {
            DWORD limit = atoi(argv[++i]), start = GetTickCount();
            int got = 0;
            while (!got && GetTickCount() - start < limit) {
                MSG msg;
                while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                    if (msg.message == MM_MCINOTIFY) {
                        printf("@notify => %u after %lu ms\n", (unsigned)msg.wParam,
                               (unsigned long)(GetTickCount() - start));
                        got = 1;
                        break;
                    }
                    DispatchMessageA(&msg);
                }
                if (!got)
                    MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
            }
            if (!got)
                printf("@notify => none\n");
        } else {
            char ret[256] = "";
            MCIERROR e = mciSendStringA(argv[i], ret, sizeof(ret), win);
            printf("%s => %lu %s\n", argv[i], (unsigned long)e, ret);
        }
        fflush(stdout);
    }
    return 0;
}
