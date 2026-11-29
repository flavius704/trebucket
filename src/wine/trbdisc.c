/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * trbdisc.exe: changes the disc in a Wine CD-ROM drive while a game runs.
 *
 *   trbdisc.exe <letter> <unix dir>
 *
 * Asks Wine's mount manager to define the drive anew as a CD-ROM on that
 * dir, the way winecfg does. The mount manager then points
 * dosdevices/<letter>: at the dir, reads the label and serial number from
 * .windows-label and .windows-serial there (it keeps them from when the
 * drive was defined, so a plain change of the link would leave the old
 * disc's), and tells the programs that a device changed. An empty dir is a
 * drive with no disc in it.
 *
 * Run by trebucket (core/discs.cpp) with the session's Wine, as
 * `wine trbdisc.exe d /path`. Exit code 0 on success, 1 with a message on
 * stderr otherwise.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* Wine's include/ddk/mountmgr.h */
#define MOUNTMGRCONTROLTYPE 0x0000006D
#define IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE \
    CTL_CODE(MOUNTMGRCONTROLTYPE, 32, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

struct mountmgr_unix_drive {
    ULONG size;
    ULONG type;
    ULONG fs_type;
    DWORD serial;
    ULONGLONG unix_dev;
    WCHAR letter;
    USHORT mount_point_offset;
    USHORT device_offset;
    USHORT label_offset;
};

int wmain(int argc, wchar_t **argv)
{
    struct mountmgr_unix_drive *in;
    HANDLE mgr;
    DWORD got;
    char *path;
    int len;
    size_t size;
    wchar_t letter;

    if (argc != 3 || wcslen(argv[1]) != 1) {
        fprintf(stderr, "usage: trbdisc.exe <letter> <unix dir>\n");
        return 1;
    }
    letter = towlower(argv[1][0]);
    if (letter < L'a' || letter > L'z') {
        fprintf(stderr, "trbdisc: %ls is not a drive letter\n", argv[1]);
        return 1;
    }
    /* Wine made the arguments out of the Unix ones as UTF-8; back to that. */
    len = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, NULL, 0, NULL, NULL);
    if (len <= 1 || argv[2][0] != L'/') {
        fprintf(stderr, "trbdisc: the dir must be an absolute Unix path\n");
        return 1;
    }
    size = sizeof(*in) + (size_t)len;
    if (size > 0xffff) {
        fprintf(stderr, "trbdisc: the path is too long\n");
        return 1;
    }
    in = calloc(1, size);
    if (!in) {
        fprintf(stderr, "trbdisc: out of memory\n");
        return 1;
    }
    path = (char *)(in + 1);
    WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, path, len, NULL, NULL);
    in->size = (ULONG)size;
    in->type = DRIVE_CDROM;
    in->letter = letter;
    in->mount_point_offset = sizeof(*in);

    mgr = CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (mgr == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "trbdisc: cannot open the mount manager (error %lu)\n", GetLastError());
        free(in);
        return 1;
    }
    if (!DeviceIoControl(mgr, IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE, in, (DWORD)size, NULL, 0, &got, NULL)) {
        fprintf(stderr, "trbdisc: the mount manager refused drive %lc: (error %lu)\n", letter, GetLastError());
        CloseHandle(mgr);
        free(in);
        return 1;
    }
    CloseHandle(mgr);
    free(in);
    return 0;
}
