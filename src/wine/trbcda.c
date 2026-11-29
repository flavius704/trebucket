/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * trbcda.dll: an MCI "cdaudio" driver for Wine that plays the audio tracks
 * of a disc image. trebucket maps a drive letter of type cdrom to the data
 * track's files and writes .trebucket-cd there: the disc's tracks and the
 * files (Unix paths) their sectors are in. This driver reads that file
 * whenever it needs the table of contents, so a disc swapped in the drive
 * is seen at the next command, and plays the sectors with waveOut. Without
 * a sound device it keeps time with a clock, so a game waiting for a
 * track to end still gets its notification.
 *
 * The messages, flags and return values follow Wine's mcicda.c, except that
 * a play that runs to its end sends MCI_NOTIFY_SUCCESSFUL, as Windows does.
 *
 * Built with mingw (i686 and x86_64); see src/wine/CMakeLists.txt.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <wchar.h>
#include <wctype.h>
#include <stdlib.h>
#include <string.h>

#define FRAMES_PER_SEC   75
#define FRAMES_PER_MIN   (FRAMES_PER_SEC * 60)
#define LEAD_IN          150            /* MSF 00:02:00 is LBA 0 */
#define RAW_SECTOR       2352
#define BUF_SECTORS      15             /* a fifth of a second */
#define BUF_COUNT        4
#define MAX_TRACKS       99
#define MAX_DESCRIPTOR   (256 * 1024)
#define DESCRIPTOR_NAME  L".trebucket-cd"

typedef struct {
    int number;
    BOOL audio;
    LONGLONG lba;          /* INDEX 01 on the disc */
    LONGLONG sectors;      /* in the file, from INDEX 01 */
    int sectorSize;
    LONGLONG offset;       /* byte of INDEX 01 in the file */
    WCHAR *path;           /* \\?\unix\... */
} Track;

typedef struct {
    int count;
    Track t[MAX_TRACKS];
    LONGLONG leadout;
} Toc;

typedef struct {
    UINT devId;
    int useCount;
    BOOL shareable;
    MCIDEVICEID notifyDevId;
    HANDLE callback;               /* HWND of the pending notification */
    DWORD timeFormat;
    WCHAR drive;
    CRITICAL_SECTION cs;           /* one command at a time */

    /* Where a play is, or stopped. Frames are MSF frames (LBA + 150). */
    volatile LONG pos;
    /* The play: a thread reading the sectors into waveOut. */
    HANDLE thread;
    HANDLE stopEvent;
    volatile LONG paused;
    volatile LONG done;            /* the thread ran to its end */
    CRITICAL_SECTION woLock;       /* wo against the thread closing it */
    HWAVEOUT wo;
    DWORD from, to;                /* frames, [from, to) */
    Toc ptoc;                      /* the table the play reads */
} Dev;

/* ------------------------------------------------------------------ */
/* The table of contents                                               */

/* X:\.trebucket-cd */
static void descriptorPath(WCHAR drive, WCHAR *out)
{
    out[0] = drive;
    out[1] = ':';
    out[2] = '\\';
    wcscpy(out + 3, DESCRIPTOR_NAME);
}

static void freeToc(Toc *toc)
{
    int i;
    for (i = 0; i < toc->count; ++i) {
        free(toc->t[i].path);
        toc->t[i].path = NULL;
    }
    toc->count = 0;
}

static WCHAR *unixPath(const char *utf8)
{
    static const WCHAR prefix[] = L"\\\\?\\unix";
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    WCHAR *w, *p;
    if (n <= 1 || utf8[0] != '/')
        return NULL;
    w = malloc((wcslen(prefix) + n) * sizeof(WCHAR));
    if (!w)
        return NULL;
    wcscpy(w, prefix);
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w + wcslen(prefix), n);
    for (p = w + wcslen(prefix); *p; ++p)
        if (*p == '/')
            *p = '\\';
    return w;
}

static BOOL parseLL(const char **s, LONGLONG *out)
{
    const char *p = *s;
    LONGLONG v = 0;
    while (*p == ' ')
        ++p;
    if (*p < '0' || *p > '9')
        return FALSE;
    while (*p >= '0' && *p <= '9') {
        if (v > (LONGLONG)1 << 50)
            return FALSE;
        v = v * 10 + (*p++ - '0');
    }
    *s = p;
    *out = v;
    return TRUE;
}

/* trebucket-cd 1
 * leadout <lba>
 * track <n> audio|data <lba> <sectors> <sector size> <offset> <path>   */
static BOOL parseToc(char *text, Toc *toc)
{
    char *line = text, *next;
    BOOL header = FALSE, haveLeadout = FALSE;
    memset(toc, 0, sizeof(*toc));
    for (; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        if (!header) {
            if (strncmp(line, "trebucket-cd 1", 14) != 0)
                return FALSE;
            header = TRUE;
        } else if (strncmp(line, "leadout ", 8) == 0) {
            const char *p = line + 8;
            haveLeadout = parseLL(&p, &toc->leadout);
        } else if (strncmp(line, "track ", 6) == 0 && toc->count < MAX_TRACKS) {
            const char *p = line + 6;
            Track *t = &toc->t[toc->count];
            LONGLONG n, size;
            if (!parseLL(&p, &n) || n < 1 || n > 99)
                continue;
            while (*p == ' ')
                ++p;
            if (strncmp(p, "audio ", 6) == 0) {
                t->audio = TRUE;
                p += 6;
            } else if (strncmp(p, "data ", 5) == 0) {
                t->audio = FALSE;
                p += 5;
            } else {
                continue;
            }
            if (!parseLL(&p, &t->lba) || !parseLL(&p, &t->sectors) || !parseLL(&p, &size)
                || !parseLL(&p, &t->offset) || size < (t->audio ? RAW_SECTOR : 2048) || size > 4096
                || t->lba > 0x7fffffff || t->sectors > 0x7fffffff)
                continue;
            while (*p == ' ')
                ++p;
            /* Before the path is made: a track left out must not keep one. */
            if (toc->count && (int)n != toc->t[toc->count - 1].number + 1)
                continue;
            t->number = (int)n;
            t->sectorSize = (int)size;
            t->path = unixPath(p);
            toc->count++;
        }
    }
    if (!header || !haveLeadout || toc->count == 0) {
        freeToc(toc);
        return FALSE;
    }
    return TRUE;
}

/* FALSE: no disc in the drive (or not one of trebucket's). */
static BOOL readToc(Dev *d, Toc *toc)
{
    WCHAR name[24];
    HANDLE h;
    DWORD size, got = 0;
    char *text;
    BOOL ok;
    descriptorPath(d->drive, name);
    h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE || size > MAX_DESCRIPTOR) {
        CloseHandle(h);
        return FALSE;
    }
    text = malloc(size + 1);
    if (!text) {
        CloseHandle(h);
        return FALSE;
    }
    ok = ReadFile(h, text, size, &got, NULL);
    CloseHandle(h);
    text[ok ? got : 0] = 0;
    ok = ok && parseToc(text, toc);
    free(text);
    return ok;
}

static DWORD trackStart(const Toc *toc, int i)
{
    return (DWORD)(toc->t[i].lba + LEAD_IN);
}

static DWORD leadoutFrame(const Toc *toc)
{
    return (DWORD)(toc->leadout + LEAD_IN);
}

/* The index of the track a frame is in. */
static int trackAt(const Toc *toc, DWORD frame)
{
    int i;
    for (i = toc->count - 1; i > 0; --i)
        if (trackStart(toc, i) <= frame)
            break;
    return i;
}

static int trackIndex(const Toc *toc, DWORD number)
{
    int i;
    for (i = 0; i < toc->count; ++i)
        if ((DWORD)toc->t[i].number == number)
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Time formats (mcicda.c)                                             */

static DWORD calcFrame(Dev *d, const Toc *toc, DWORD time, BOOL *ok)
{
    *ok = TRUE;
    switch (d->timeFormat) {
    case MCI_FORMAT_MILLISECONDS:
        return time ? ((time - 1) * FRAMES_PER_SEC + 500) / 1000 : 0;
    case MCI_FORMAT_MSF:
        return FRAMES_PER_MIN * MCI_MSF_MINUTE(time) + FRAMES_PER_SEC * MCI_MSF_SECOND(time)
             + MCI_MSF_FRAME(time);
    case MCI_FORMAT_TMSF:
    default: {
        int i = trackIndex(toc, MCI_TMSF_TRACK(time));
        if (i < 0) {
            *ok = FALSE;
            return 0;
        }
        return trackStart(toc, i) + FRAMES_PER_MIN * MCI_TMSF_MINUTE(time)
             + FRAMES_PER_SEC * MCI_TMSF_SECOND(time) + MCI_TMSF_FRAME(time);
    }
    }
}

static DWORD calcTime(const Toc *toc, DWORD format, DWORD frame, DWORD *ret)
{
    DWORD m, s, f;
    int i;
    switch (format) {
    case MCI_FORMAT_MILLISECONDS:
        *ret = 0;
        return (DWORD)(((ULONGLONG)frame * 1000) / FRAMES_PER_SEC + 1);
    case MCI_FORMAT_MSF:
        m = frame / FRAMES_PER_MIN;
        s = (frame - FRAMES_PER_MIN * m) / FRAMES_PER_SEC;
        f = frame - FRAMES_PER_MIN * m - FRAMES_PER_SEC * s;
        *ret = MCI_COLONIZED3_RETURN;
        return MCI_MAKE_MSF(m, s, f);
    case MCI_FORMAT_TMSF:
    default:
        if (!toc || frame < trackStart(toc, 0) || frame > leadoutFrame(toc)) {
            *ret = 0;
            return 0;
        }
        i = trackAt(toc, frame);
        frame -= trackStart(toc, i);
        m = frame / FRAMES_PER_MIN;
        s = (frame - FRAMES_PER_MIN * m) / FRAMES_PER_SEC;
        f = frame - FRAMES_PER_MIN * m - FRAMES_PER_SEC * s;
        *ret = MCI_COLONIZED4_RETURN;
        return MCI_MAKE_TMSF(toc->t[i].number, m, s, f);
    }
}

/* Moves a frame past data tracks to the next audio one (or the lead-out). */
static DWORD skipDataTracks(const Toc *toc, DWORD *frame)
{
    int i;
    if (*frame < trackStart(toc, 0) || *frame >= leadoutFrame(toc))
        return MCIERR_OUTOFRANGE;
    for (i = trackAt(toc, *frame); i < toc->count; ++i)
        if (toc->t[i].audio)
            break;
    if (i < toc->count) {
        if (trackStart(toc, i) > *frame)
            *frame = trackStart(toc, i);
    } else {
        *frame = leadoutFrame(toc);
    }
    if (*frame == leadoutFrame(toc))
        (*frame)--;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Playing                                                             */

typedef struct {
    int track;          /* index of the open file's track, -1 */
    HANDLE file;
    const WCHAR *path;
} Reader;

static HANDLE fileFor(Reader *r, const Toc *toc, int i)
{
    if (r->file != INVALID_HANDLE_VALUE && r->path && toc->t[i].path && wcscmp(r->path, toc->t[i].path) == 0)
        return r->file;
    if (r->file != INVALID_HANDLE_VALUE)
        CloseHandle(r->file);
    r->file = INVALID_HANDLE_VALUE;
    r->path = toc->t[i].path;
    if (r->path)
        r->file = CreateFileW(r->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    return r->file;
}

/* `count` sectors from `frame` into out; what is not audio in the image
 * (data tracks, gaps the file leaves out, a missing file) is silence. */
static void readSectors(Reader *r, const Toc *toc, DWORD frame, DWORD count, BYTE *out)
{
    while (count) {
        LONGLONG lba = (LONGLONG)frame - LEAD_IN;
        int i = trackAt(toc, frame);
        const Track *t = &toc->t[i];
        LONGLONG rel = lba - t->lba;
        DWORD run = 1;
        BOOL done = FALSE;
        if (t->audio && rel >= 0 && rel < t->sectors) {
            HANDLE h = fileFor(r, toc, i);
            LONGLONG left = t->sectors - rel;
            if (t->sectorSize == RAW_SECTOR)
                run = (DWORD)(left < count ? left : count);
            if (h != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER at;
                DWORD want = run * RAW_SECTOR, got = 0;
                at.QuadPart = t->offset + rel * t->sectorSize;
                if (SetFilePointerEx(h, at, NULL, FILE_BEGIN) && ReadFile(h, out, want, &got, NULL)) {
                    if (got < want)
                        memset(out + got, 0, want - got);
                    done = TRUE;
                }
            }
        } else if (i + 1 < toc->count) {
            /* The gap before the next track: silence up to it. */
            LONGLONG gap = toc->t[i + 1].lba - lba;
            if (gap > 1)
                run = (DWORD)(gap < count ? gap : count);
        }
        if (!done)
            memset(out, 0, run * RAW_SECTOR);
        out += run * RAW_SECTOR;
        frame += run;
        count -= run;
    }
}

static void notify(Dev *d, UINT status)
{
    HANDLE cb = InterlockedExchangePointer(&d->callback, NULL);
    if (cb)
        mciDriverNotify(cb, d->notifyDevId, status);
}

static DWORD wavePosition(HWAVEOUT wo)
{
    MMTIME t;
    t.wType = TIME_BYTES;
    if (waveOutGetPosition(wo, &t, sizeof(t)) != MMSYSERR_NOERROR)
        return 0;
    if (t.wType == TIME_BYTES)
        return t.u.cb / RAW_SECTOR;
    if (t.wType == TIME_SAMPLES)
        return (DWORD)((ULONGLONG)t.u.sample * 4 / RAW_SECTOR);
    if (t.wType == TIME_MS)
        return (DWORD)((ULONGLONG)t.u.ms * FRAMES_PER_SEC / 1000);
    return 0;
}

static DWORD WINAPI playThread(void *arg)
{
    Dev *d = arg;
    const Toc *toc = &d->ptoc;
    DWORD next = d->from;        /* the next sector to read */
    BOOL finished = FALSE;
    Reader r = {-1, INVALID_HANDLE_VALUE, NULL};
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HWAVEOUT wo = NULL;
    WAVEFORMATEX fmt;
    WAVEHDR hdr[BUF_COUNT];
    BYTE *buf = NULL;
    int i;

    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = 44100;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = 44100 * 4;
    memset(hdr, 0, sizeof(hdr));

    if (ev && (buf = malloc(BUF_COUNT * BUF_SECTORS * RAW_SECTOR))
        && waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)ev, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR) {
        int queued = 0;
        EnterCriticalSection(&d->woLock);
        d->wo = wo;
        if (d->paused)
            waveOutPause(wo);
        LeaveCriticalSection(&d->woLock);
        for (i = 0; i < BUF_COUNT; ++i) {
            hdr[i].lpData = (LPSTR)(buf + i * BUF_SECTORS * RAW_SECTOR);
            hdr[i].dwBufferLength = BUF_SECTORS * RAW_SECTOR;
            waveOutPrepareHeader(wo, &hdr[i], sizeof(hdr[i]));
            hdr[i].dwFlags |= WHDR_DONE;
        }
        for (;;) {
            HANDLE wait[2] = {d->stopEvent, ev};
            /* Refill what has played. */
            for (i = 0; i < BUF_COUNT; ++i) {
                if (!(hdr[i].dwFlags & WHDR_DONE))
                    continue;
                if (hdr[i].dwUser) {
                    hdr[i].dwUser = 0;
                    --queued;
                }
                if (next < d->to) {
                    DWORD n = d->to - next < BUF_SECTORS ? d->to - next : BUF_SECTORS;
                    readSectors(&r, toc, next, n, (BYTE *)hdr[i].lpData);
                    next += n;
                    hdr[i].dwBufferLength = n * RAW_SECTOR;
                    hdr[i].dwFlags &= ~WHDR_DONE;
                    hdr[i].dwUser = 1;
                    ++queued;
                    waveOutWrite(wo, &hdr[i], sizeof(hdr[i]));
                }
            }
            {
                DWORD at = d->from + wavePosition(wo);
                InterlockedExchange(&d->pos, (LONG)(at < d->to ? at : d->to));
            }
            if (!queued && next >= d->to) {
                finished = TRUE;
                break;
            }
            if (WaitForMultipleObjects(2, wait, FALSE, 50) == WAIT_OBJECT_0)
                break;
        }
        EnterCriticalSection(&d->woLock);
        waveOutReset(wo);
        for (i = 0; i < BUF_COUNT; ++i)
            waveOutUnprepareHeader(wo, &hdr[i], sizeof(hdr[i]));
        waveOutClose(wo);
        d->wo = NULL;
        LeaveCriticalSection(&d->woLock);
    } else {
        /* No sound device: a clock that pauses with the play. */
        ULONGLONG played = 0, last = GetTickCount64();
        for (;;) {
            ULONGLONG now = GetTickCount64();
            DWORD at;
            if (!d->paused)
                played += now - last;
            last = now;
            at = d->from + (DWORD)(played * FRAMES_PER_SEC / 1000);
            InterlockedExchange(&d->pos, (LONG)(at < d->to ? at : d->to));
            if (at >= d->to) {
                finished = TRUE;
                break;
            }
            if (WaitForSingleObject(d->stopEvent, 20) == WAIT_OBJECT_0)
                break;
        }
    }
    if (r.file != INVALID_HANDLE_VALUE)
        CloseHandle(r.file);
    free(buf);
    if (ev)
        CloseHandle(ev);
    if (finished) {
        InterlockedExchange(&d->pos, (LONG)d->to);
        /* Before the notification: a status asked on it sees the stop. */
        InterlockedExchange(&d->done, 1);
        notify(d, MCI_NOTIFY_SUCCESSFUL);
    }
    return 0;
}

/* Ends the play, if there is one; the position stays where it got to. */
static void stopPlay(Dev *d)
{
    if (!d->thread)
        return;
    SetEvent(d->stopEvent);
    WaitForSingleObject(d->thread, INFINITE);
    CloseHandle(d->thread);
    CloseHandle(d->stopEvent);
    d->thread = NULL;
    d->stopEvent = NULL;
    d->paused = FALSE;
    d->done = 0;
    freeToc(&d->ptoc);
}

static BOOL playing(Dev *d)
{
    if (d->thread && (d->done || WaitForSingleObject(d->thread, 0) == WAIT_OBJECT_0))
        stopPlay(d);    /* it ran to its end */
    return d->thread != NULL;
}

static DWORD mode(Dev *d)
{
    Toc toc;
    if (playing(d))
        return d->paused ? MCI_MODE_PAUSE : MCI_MODE_PLAY;
    if (!readToc(d, &toc))
        return MCI_MODE_OPEN;
    freeToc(&toc);
    return MCI_MODE_STOP;
}

/* ------------------------------------------------------------------ */
/* The commands                                                        */

static Dev *openDev(UINT id)
{
    Dev *d = (Dev *)mciGetDriverData(id);
    return d && d->useCount ? d : NULL;
}

static void notifyNew(Dev *d, DWORD_PTR cb, UINT status)
{
    HANDLE old = InterlockedExchangePointer(&d->callback, NULL);
    if (old)
        mciDriverNotify(old, d->notifyDevId, MCI_NOTIFY_SUPERSEDED);
    mciDriverNotify((HANDLE)(DWORD_PTR)LOWORD(cb), d->notifyDevId, status);
}

static DWORD cmdOpen(Dev *d, DWORD flags, MCI_OPEN_PARMSW *p)
{
    WCHAR root[4] = L"A:\\";
    WCHAR drive = 0;
    if (!p)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (d->useCount > 0) {
        if (d->shareable && (flags & MCI_OPEN_SHAREABLE))
            ++d->useCount;
        else
            return MCIERR_MUST_USE_SHAREABLE;
    } else {
        d->useCount = 1;
        d->shareable = (flags & MCI_OPEN_SHAREABLE) != 0;
    }
    if (flags & MCI_OPEN_ELEMENT) {
        const WCHAR *e = p->lpstrElementName;
        if ((flags & MCI_OPEN_ELEMENT_ID) || !e || !iswalpha(e[0])) {
            --d->useCount;
            return (flags & MCI_OPEN_ELEMENT_ID) ? MCIERR_FLAGS_NOT_COMPATIBLE : MCIERR_INVALID_FILE;
        }
        root[0] = towupper(e[0]);
        if (GetDriveTypeW(root) != DRIVE_CDROM) {
            --d->useCount;
            return MCIERR_INVALID_FILE;
        }
        drive = root[0];
    } else {
        /* The first cdrom drive trebucket put a disc in, else the first one. */
        WCHAR first = 0;
        for (; root[0] <= 'Z'; root[0]++) {
            WCHAR name[24];
            if (GetDriveTypeW(root) != DRIVE_CDROM)
                continue;
            if (!first)
                first = root[0];
            descriptorPath(root[0], name);
            if (GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES) {
                drive = root[0];
                break;
            }
        }
        if (!drive)
            drive = first;
        if (!drive) {
            --d->useCount;
            return MCIERR_CANNOT_LOAD_DRIVER;
        }
    }
    if (d->useCount == 1) {
        d->drive = drive;
        d->notifyDevId = p->wDeviceID;
        d->timeFormat = MCI_FORMAT_MSF;
        {
            Toc toc;
            if (readToc(d, &toc)) {
                d->pos = trackStart(&toc, 0);
                freeToc(&toc);
            } else {
                d->pos = LEAD_IN;
            }
        }
    }
    if (flags & MCI_NOTIFY)
        mciDriverNotify((HANDLE)(DWORD_PTR)LOWORD(p->dwCallback), p->wDeviceID, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdClose(Dev *d, DWORD flags, MCI_GENERIC_PARMS *p)
{
    stopPlay(d);
    notify(d, MCI_NOTIFY_ABORTED);
    --d->useCount;
    if ((flags & MCI_NOTIFY) && p)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdGetDevCaps(Dev *d, DWORD flags, MCI_GETDEVCAPS_PARMS *p)
{
    if (!p)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (!(flags & MCI_GETDEVCAPS_ITEM))
        return MCIERR_MISSING_PARAMETER;
    switch (p->dwItem) {
    case MCI_GETDEVCAPS_CAN_RECORD:
    case MCI_GETDEVCAPS_HAS_VIDEO:
    case MCI_GETDEVCAPS_USES_FILES:
    case MCI_GETDEVCAPS_COMPOUND_DEVICE:
    case MCI_GETDEVCAPS_CAN_SAVE:
        p->dwReturn = MAKEMCIRESOURCE(FALSE, MCI_FALSE);
        break;
    case MCI_GETDEVCAPS_HAS_AUDIO:
    case MCI_GETDEVCAPS_CAN_EJECT:
    case MCI_GETDEVCAPS_CAN_PLAY:
        p->dwReturn = MAKEMCIRESOURCE(TRUE, MCI_TRUE);
        break;
    case MCI_GETDEVCAPS_DEVICE_TYPE:
        p->dwReturn = MAKEMCIRESOURCE(MCI_DEVTYPE_CD_AUDIO, MCI_DEVTYPE_CD_AUDIO);
        break;
    default:
        return MCIERR_UNSUPPORTED_FUNCTION;
    }
    if (flags & MCI_NOTIFY)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return MCI_RESOURCE_RETURNED;
}

/* The identity Wine's mcicda gives a disc. */
static DWORD serialOf(const Toc *toc)
{
    DWORD serial = 0, start = trackStart(toc, 0), end = leadoutFrame(toc);
    int i;
    for (i = 0; i < toc->count; ++i) {
        DWORD f = trackStart(toc, i);
        serial += ((f / FRAMES_PER_MIN) << 16) | (((f / FRAMES_PER_SEC) % 60) << 8) | (f % FRAMES_PER_SEC);
    }
    if (toc->count < 3)
        serial += (start % FRAMES_PER_SEC) + (end - start);
    return serial;
}

static DWORD cmdInfo(Dev *d, DWORD flags, MCI_INFO_PARMSW *p)
{
    WCHAR buffer[16];
    const WCHAR *str = NULL;
    if (!p || !p->lpstrReturn)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (flags & MCI_INFO_PRODUCT) {
        str = L"trebucket CD audio";
    } else if (flags & MCI_INFO_MEDIA_UPC) {
        return MCIERR_NO_IDENTITY;
    } else if (flags & MCI_INFO_MEDIA_IDENTITY) {
        Toc toc;
        if (!readToc(d, &toc))
            return MCIERR_DEVICE_NOT_READY;
        _ultow(serialOf(&toc), buffer, 10);
        freeToc(&toc);
        str = buffer;
    } else {
        return MCIERR_MISSING_PARAMETER;
    }
    if (!p->dwRetSize)
        return MCIERR_PARAM_OVERFLOW;
    lstrcpynW(p->lpstrReturn, str, p->dwRetSize);
    if (flags & MCI_NOTIFY)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdStatus(Dev *d, DWORD flags, MCI_STATUS_PARMS *p)
{
    DWORD ret = 0;
    Toc toc;
    BOOL haveToc;
    if (!p)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (!(flags & MCI_STATUS_ITEM))
        return MCIERR_MISSING_PARAMETER;
    switch (p->dwItem) {
    case MCI_STATUS_MODE: {
        DWORD m = mode(d);
        p->dwReturn = MAKEMCIRESOURCE(m, m);
        ret = MCI_RESOURCE_RETURNED;
        goto done;
    }
    case MCI_STATUS_MEDIA_PRESENT:
        p->dwReturn = mode(d) == MCI_MODE_OPEN ? MAKEMCIRESOURCE(FALSE, MCI_FALSE) : MAKEMCIRESOURCE(TRUE, MCI_TRUE);
        ret = MCI_RESOURCE_RETURNED;
        goto done;
    case MCI_STATUS_READY:
        p->dwReturn = mode(d) == MCI_MODE_OPEN ? MAKEMCIRESOURCE(FALSE, MCI_FALSE) : MAKEMCIRESOURCE(TRUE, MCI_TRUE);
        ret = MCI_RESOURCE_RETURNED;
        goto done;
    case MCI_STATUS_TIME_FORMAT:
        p->dwReturn = MAKEMCIRESOURCE(d->timeFormat, MCI_FORMAT_RETURN_BASE + d->timeFormat);
        ret = MCI_RESOURCE_RETURNED;
        goto done;
    }

    haveToc = readToc(d, &toc);
    if (!haveToc)
        return MCIERR_DEVICE_NOT_READY;
    switch (p->dwItem) {
    case MCI_STATUS_CURRENT_TRACK:
        playing(d);
        p->dwReturn = toc.t[trackAt(&toc, (DWORD)d->pos)].number;
        break;
    case MCI_STATUS_LENGTH: {
        DWORD frames;
        if (flags & MCI_TRACK) {
            int i = trackIndex(&toc, p->dwTrack);
            if (i < 0) {
                ret = MCIERR_OUTOFRANGE;
                break;
            }
            frames = (i + 1 < toc.count ? trackStart(&toc, i + 1) : leadoutFrame(&toc)) - trackStart(&toc, i);
            /* Windows gives the last track one frame less (mcicda.c). */
            if (i + 1 == toc.count)
                frames--;
        } else {
            frames = leadoutFrame(&toc) - trackStart(&toc, 0) - 1;
        }
        p->dwReturn = calcTime(&toc, d->timeFormat == MCI_FORMAT_TMSF ? MCI_FORMAT_MSF : d->timeFormat, frames, &ret);
        break;
    }
    case MCI_STATUS_NUMBER_OF_TRACKS:
        p->dwReturn = toc.count;
        break;
    case MCI_STATUS_POSITION: {
        DWORD frame;
        switch (flags & (MCI_STATUS_START | MCI_TRACK)) {
        case MCI_STATUS_START:
            frame = trackStart(&toc, 0);
            break;
        case MCI_TRACK: {
            int i = trackIndex(&toc, p->dwTrack);
            if (i < 0) {
                ret = MCIERR_OUTOFRANGE;
                goto out;
            }
            frame = trackStart(&toc, i);
            break;
        }
        case 0:
            playing(d);
            frame = (DWORD)d->pos;
            break;
        default:
            ret = MCIERR_FLAGS_NOT_COMPATIBLE;
            goto out;
        }
        p->dwReturn = calcTime(&toc, d->timeFormat, frame, &ret);
        break;
    }
    case 4001: /* what FullCD asks (mcicda.c) */
    case MCI_CDA_STATUS_TYPE_TRACK: {
        int i;
        if (!(flags & MCI_TRACK)) {
            ret = MCIERR_MISSING_PARAMETER;
            break;
        }
        i = trackIndex(&toc, p->dwTrack);
        if (i < 0)
            ret = MCIERR_OUTOFRANGE;
        else {
            /* The string comes from this DLL's table (trbcda.rc). */
            WORD t = toc.t[i].audio ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
            p->dwReturn = MAKEMCIRESOURCE(t, t);
            ret = MCI_RESOURCE_RETURNED | MCI_RESOURCE_DRIVER;
        }
        break;
    }
    default:
        ret = MCIERR_UNSUPPORTED_FUNCTION;
        break;
    }
out:
    freeToc(&toc);
    if (LOWORD(ret))    /* an error; the high word says how to read dwReturn */
        return ret;
done:
    if (flags & MCI_NOTIFY)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return ret;
}

static DWORD cmdPlay(Dev *d, DWORD flags, MCI_PLAY_PARMS *p)
{
    DWORD start, end, ret;
    BOOL ok;
    Toc toc;
    HANDLE old;
    if (!p)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (!readToc(d, &toc))
        return MCIERR_DEVICE_NOT_READY;
    playing(d);
    if (flags & MCI_FROM) {
        start = calcFrame(d, &toc, p->dwFrom, &ok);
        if (!ok) {
            freeToc(&toc);
            return MCIERR_OUTOFRANGE;
        }
    } else {
        start = (DWORD)d->pos;
    }
    if ((ret = skipDataTracks(&toc, &start))) {
        freeToc(&toc);
        return ret;
    }
    if (flags & MCI_TO) {
        end = calcFrame(d, &toc, p->dwTo, &ok);
        if (!ok) {
            freeToc(&toc);
            return MCIERR_OUTOFRANGE;
        }
        if ((ret = skipDataTracks(&toc, &end))) {
            freeToc(&toc);
            return ret;
        }
    } else {
        end = leadoutFrame(&toc) - 1;
    }
    if (end < start) {
        freeToc(&toc);
        return MCIERR_OUTOFRANGE;
    }

    stopPlay(d);
    old = InterlockedExchangePointer(&d->callback,
                                     (flags & MCI_NOTIFY) ? (HANDLE)(DWORD_PTR)LOWORD(p->dwCallback) : NULL);
    if (old)
        mciDriverNotify(old, d->notifyDevId, MCI_NOTIFY_ABORTED);
    d->pos = start;
    if (start == end) {
        freeToc(&toc);
        notify(d, MCI_NOTIFY_SUCCESSFUL);
        return 0;
    }

    d->from = start;
    d->to = end;
    d->paused = FALSE;
    d->ptoc = toc;     /* the thread's now */
    d->stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    d->thread = d->stopEvent ? CreateThread(NULL, 0, playThread, d, 0, NULL) : NULL;
    if (!d->thread) {
        if (d->stopEvent)
            CloseHandle(d->stopEvent);
        d->stopEvent = NULL;
        freeToc(&d->ptoc);
        InterlockedExchangePointer(&d->callback, NULL);
        return MCIERR_HARDWARE;
    }
    if (flags & MCI_WAIT) {
        WaitForSingleObject(d->thread, INFINITE);
        playing(d);
    }
    return 0;
}

static DWORD cmdStop(Dev *d, DWORD flags, MCI_GENERIC_PARMS *p)
{
    notify(d, MCI_NOTIFY_ABORTED);
    stopPlay(d);
    if ((flags & MCI_NOTIFY) && p)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdPause(Dev *d, DWORD flags, MCI_GENERIC_PARMS *p, BOOL pause)
{
    if (pause)
        notify(d, MCI_NOTIFY_ABORTED);
    if (playing(d)) {
        EnterCriticalSection(&d->woLock);
        d->paused = pause;
        if (d->wo) {
            if (pause)
                waveOutPause(d->wo);
            else
                waveOutRestart(d->wo);
        }
        LeaveCriticalSection(&d->woLock);
    }
    if ((flags & MCI_NOTIFY) && p)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdSeek(Dev *d, DWORD flags, MCI_SEEK_PARMS *p)
{
    DWORD at, ret, position = flags & (MCI_SEEK_TO_START | MCI_SEEK_TO_END | MCI_TO);
    BOOL ok = TRUE;
    Toc toc;
    if (!p)
        return MCIERR_NULL_PARAMETER_BLOCK;
    if (!position)
        return MCIERR_MISSING_PARAMETER;
    if (position & (position - 1))
        return MCIERR_FLAGS_NOT_COMPATIBLE;
    cmdStop(d, MCI_WAIT, NULL);
    if (!readToc(d, &toc))
        return MCIERR_DEVICE_NOT_READY;
    if (position == MCI_SEEK_TO_START)
        at = trackStart(&toc, 0);
    else if (position == MCI_SEEK_TO_END)
        at = leadoutFrame(&toc) - 1;
    else
        at = calcFrame(d, &toc, p->dwTo, &ok);
    ret = ok ? skipDataTracks(&toc, &at) : MCIERR_OUTOFRANGE;
    freeToc(&toc);
    if (ret)
        return ret;
    d->pos = at;
    if (flags & MCI_NOTIFY)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

static DWORD cmdSet(Dev *d, DWORD flags, MCI_SET_PARMS *p)
{
    /* The door: there is none; MCI_SET_AUDIO: no volume of its own. */
    if (!p)
        return (flags & ~(MCI_SET_DOOR_OPEN | MCI_SET_DOOR_CLOSED | MCI_WAIT)) ? MCIERR_NULL_PARAMETER_BLOCK : 0;
    if (flags & MCI_SET_TIME_FORMAT) {
        switch (p->dwTimeFormat) {
        case MCI_FORMAT_MILLISECONDS:
        case MCI_FORMAT_MSF:
        case MCI_FORMAT_TMSF:
            d->timeFormat = p->dwTimeFormat;
            break;
        default:
            return MCIERR_BAD_TIME_FORMAT;
        }
    }
    if (flags & MCI_NOTIFY)
        notifyNew(d, p->dwCallback, MCI_NOTIFY_SUCCESSFUL);
    return 0;
}

/* ------------------------------------------------------------------ */
/* The driver                                                          */

static DWORD drvOpen(MCI_OPEN_DRIVER_PARMS *modp)
{
    Dev *d;
    if (!modp)
        return 0xFFFFFFFF;    /* the session instance (driver.c) */
    d = calloc(1, sizeof(*d));
    if (!d)
        return 0;
    d->devId = modp->wDeviceID;
    InitializeCriticalSection(&d->cs);
    InitializeCriticalSection(&d->woLock);
    mciSetDriverData(d->devId, (DWORD_PTR)d);
    modp->wCustomCommandTable = MCI_NO_COMMAND_TABLE;
    modp->wType = MCI_DEVTYPE_CD_AUDIO;
    return modp->wDeviceID;
}

static DWORD drvClose(DWORD_PTR id)
{
    Dev *d = (Dev *)mciGetDriverData((UINT)id);
    if (d) {
        stopPlay(d);
        DeleteCriticalSection(&d->woLock);
        DeleteCriticalSection(&d->cs);
        free(d);
        mciSetDriverData((UINT)id, 0);
    }
    return id == 0xFFFFFFFF ? 1 : 0;
}

LRESULT CALLBACK DriverProc(DWORD_PTR id, HDRVR drv, UINT msg, LPARAM p1, LPARAM p2)
{
    Dev *d;
    LRESULT ret;
    switch (msg) {
    case DRV_LOAD:
    case DRV_FREE:
    case DRV_ENABLE:
    case DRV_DISABLE:
    case DRV_QUERYCONFIGURE:
    case DRV_CONFIGURE:
        return 1;
    case DRV_INSTALL:
    case DRV_REMOVE:
        return DRVCNF_RESTART;
    case DRV_OPEN:
        return drvOpen((MCI_OPEN_DRIVER_PARMS *)p2);
    case DRV_CLOSE:
        return drvClose(id);
    }
    if (id == 0xFFFFFFFF)
        return MCIERR_UNSUPPORTED_FUNCTION;

    switch (msg) {
    case MCI_OPEN_DRIVER:
    case MCI_CLOSE_DRIVER:
    case MCI_GETDEVCAPS:
    case MCI_INFO:
    case MCI_STATUS:
    case MCI_SET:
    case MCI_PLAY:
    case MCI_STOP:
    case MCI_PAUSE:
    case MCI_RESUME:
    case MCI_SEEK:
        break;
    case MCI_RECORD:
    case MCI_LOAD:
    case MCI_SAVE:
        return MCIERR_UNSUPPORTED_FUNCTION;
    case MCI_BREAK: case MCI_FREEZE: case MCI_PUT: case MCI_REALIZE: case MCI_UNFREEZE:
    case MCI_UPDATE: case MCI_WHERE: case MCI_STEP: case MCI_SPIN: case MCI_ESCAPE:
    case MCI_COPY: case MCI_CUT: case MCI_DELETE: case MCI_PASTE: case MCI_WINDOW:
    case MCI_OPEN: case MCI_CLOSE:
        return MCIERR_UNRECOGNIZED_COMMAND;
    default:
        return DefDriverProc(id, drv, msg, p1, p2);
    }

    d = (Dev *)mciGetDriverData((UINT)id);
    if (!d)
        return MCIERR_INVALID_DEVICE_ID;
    EnterCriticalSection(&d->cs);
    if (msg == MCI_OPEN_DRIVER) {
        ret = cmdOpen(d, (DWORD)p1, (MCI_OPEN_PARMSW *)p2);
    } else if (!openDev((UINT)id)) {
        ret = MCIERR_INVALID_DEVICE_ID;
    } else {
        switch (msg) {
        case MCI_CLOSE_DRIVER: ret = cmdClose(d, (DWORD)p1, (MCI_GENERIC_PARMS *)p2); break;
        case MCI_GETDEVCAPS:   ret = cmdGetDevCaps(d, (DWORD)p1, (MCI_GETDEVCAPS_PARMS *)p2); break;
        case MCI_INFO:         ret = cmdInfo(d, (DWORD)p1, (MCI_INFO_PARMSW *)p2); break;
        case MCI_STATUS:       ret = cmdStatus(d, (DWORD)p1, (MCI_STATUS_PARMS *)p2); break;
        case MCI_SET:          ret = cmdSet(d, (DWORD)p1, (MCI_SET_PARMS *)p2); break;
        case MCI_PLAY:         ret = cmdPlay(d, (DWORD)p1, (MCI_PLAY_PARMS *)p2); break;
        case MCI_STOP:         ret = cmdStop(d, (DWORD)p1, (MCI_GENERIC_PARMS *)p2); break;
        case MCI_PAUSE:        ret = cmdPause(d, (DWORD)p1, (MCI_GENERIC_PARMS *)p2, TRUE); break;
        case MCI_RESUME:       ret = cmdPause(d, (DWORD)p1, (MCI_GENERIC_PARMS *)p2, FALSE); break;
        default:               ret = cmdSeek(d, (DWORD)p1, (MCI_SEEK_PARMS *)p2); break;
        }
    }
    LeaveCriticalSection(&d->cs);
    return ret;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(inst);
    return TRUE;
}
