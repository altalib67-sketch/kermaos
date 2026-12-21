/*
 * apps.c — app registry, launching, icons, shared UI helpers, and the
 * "not available yet" dialog for placeholder apps.
 */

#include "apps.h"
#include "iconset.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../mm/pmm.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../arch/x86_64/cpu.h"
#include "../um/um.h"
#include "../gdi/icon.h"
#include "../fs/ramfs.h"
#include "../fs/persist.h"

/* -----------------------------------------------------------------------
 * App/player phase marker (v5, Part 3): the Firefox-launch wedge on the
 * Acer left no trace, so the last app phase is persisted to
 * C:\apphase.txt (flushed on change, volume sync throttled) — after a
 * freeze and a hard power cycle, the file names where startup stopped:
 * launch-begin -> launch-spawned -> program-first-window, and the
 * player's open/load/play/finished/close around them.
 * ----------------------------------------------------------------------- */
static UINT64 g_app_phase_sync;
void AppPhaseNote(const char *phase, const char *detail)
{
    kprintf("[PHASE] %s (%s)\n", phase, detail ? detail : "");
    RamNode *root = RamfsRoot();
    if (!root) return;
    RamNode *f = RamfsFind(root, "apphase.txt");
    if (!f) f = RamfsCreate(root, "apphase.txt", false);
    if (!f) return;
    char buf[256];
    int n = ksnprintf(buf, sizeof(buf),
        "last app phase: %s (%s) at tick %llu - if the machine froze, "
        "this was the last step that completed.\n",
        phase, detail ? detail : "", (unsigned long long)sched_ticks());
    if (n > 0) RamfsWrite(f, buf, (UINT32)n);
    if (PersistActive() && sched_ticks() - g_app_phase_sync >= 50) {
        g_app_phase_sync = sched_ticks();
        PersistSync();
    }
}

static const AppInfo g_apps[APP_COUNT] = {
    [APP_TERMINAL]    = { "Terminal",               ">_", GDI_C(0x1E,0x1E,0x1E), true,  true  },
    [APP_EXPLORER]    = { "File Explorer",          "",   GDI_C(0xF6,0xCE,0x52), true,  true  },
    [APP_NOTEPAD]     = { "Notepad",                "",   GDI_C(0x4A,0x7B,0xD0), true,  true  },
    [APP_SETTINGS]    = { "Settings",               "",   GDI_C(0x5A,0x5A,0x64), true,  false },
    [APP_CALENDAR]    = { "Calendar",               "",   GDI_C(0xD0,0x40,0x40), true,  false },
    [APP_FIREFOX]     = { "Firefox",                "Fx", GDI_C(0xE6,0x5A,0x1C), true, true },
    [APP_NETSURF]     = { "NetSurf",                "",   GDI_C(0x3A,0x6E,0xF0), true,  true  },
    [APP_STORE]       = { "App Store",              "",   GDI_C(0x18,0x6A,0xD8), true,  false },
    [APP_PHOTOS]      = { "Photos",                 "",   GDI_C(0x2E,0xA0,0x8A), true,  true  },
    [APP_MEDIAPLAYER] = { "Media Player",           "",   GDI_C(0x7A,0x2A,0xC8), true,  false },
    [APP_SETUP]       = { "Install Kandaka",         "",   GDI_C(0x1C,0x6E,0xC8), true,  false },
    [APP_WELCOME]     = { "Welcome to Kandaka",      "",   GDI_C(0x2A,0x9A,0x7A), true,  false },
    [APP_XBOX]        = { "Xbox",                   "X",  GDI_C(0x10,0x7C,0x10), false, false },
    [APP_SKYPE]       = { "Skype",                  "S",  GDI_C(0x1E,0x9A,0xE0), false, false },
    [APP_PHOTOSHOP]   = { "Adobe Photoshop 2025",   "Ps", GDI_C(0x05,0x1A,0x2E), false, false },
    [APP_ILLUSTRATOR] = { "Adobe Illustrator 2025", "Ai", GDI_C(0x2A,0x12,0x00), false, false },
    [APP_CLIPCHAMP]   = { "Clipchamp",              "C",  GDI_C(0x7A,0x3C,0xE0), false, false },
    [APP_VSTUDIO]     = { "Visual Studio",          "VS", GDI_C(0x6A,0x2A,0xC8), false, false },
    [APP_PAINT]       = { "Paint",                  "",   GDI_C(0xF2,0xC8,0x3A), false, false },
    [APP_TIPS]        = { "Microsoft Tips",         "",   GDI_C(0xF2,0xD0,0x3A), false, false },
    [APP_POWERPOINT]  = { "PowerPoint",             "P",  GDI_C(0xD0,0x4A,0x28), false, false },
    [APP_BLENDER]     = { "Blender",                "",   GDI_C(0xE8,0x7A,0x22), false, false },
    [APP_BING]        = { "Bing Search",            "b",  GDI_C(0x10,0xA0,0x88), false, false },
    [APP_SOLITAIRE]   = { "Solitaire",              "Sol",GDI_C(0x12,0x6A,0x3A), false, false },
    [APP_TODO]        = { "Microsoft To Do",        "",   GDI_C(0x2A,0x6A,0xE0), false, false },
    [APP_TASKMGR]     = { "Task Manager",           "",   GDI_C(0x1C,0x8C,0x5A), true,  false },
};

const AppInfo *AppGetInfo(AppId id)
{
    return (id >= 0 && id < APP_COUNT) ? &g_apps[id] : &g_apps[APP_TERMINAL];
}

/* -----------------------------------------------------------------------
 * Launching
 * ----------------------------------------------------------------------- */
#define RECENT_MAX 9
static AppId g_recent[RECENT_MAX];
static int   g_recent_n;

static void note_recent(AppId id)
{
    int i = 0;
    while (i < g_recent_n && g_recent[i] != id) i++;
    if (i == g_recent_n && g_recent_n < RECENT_MAX) g_recent_n++;
    if (i == RECENT_MAX) i = RECENT_MAX - 1;
    for (; i > 0; i--) g_recent[i] = g_recent[i - 1];
    g_recent[0] = id;
}

int AppRecent(AppId *out, int max)
{
    int n = g_recent_n < max ? g_recent_n : max;
    for (int i = 0; i < n; i++) out[i] = g_recent[i];
    return n;
}

/* NetSurf is a Windows program (tools/build_netsurf.py); started from the
 * desktop it has no console and runs on its own until its window closes */
static void netsurf_launch(void)
{
    RamNode *exe = RamfsResolve(NULL, "\\Programs\\NetSurf\\netsurf.exe");
    if (!exe || !UmSpawnDetached(exe, "netsurf", exe->parent))
        kprintf("[APPS] Cannot start NetSurf: %s\n", exe ? "out of memory" : "not installed");
}

/* The bundled payload uses the same location as the App Store package. */
static void firefox_launch(void)
{
    RamNode *exe = RamfsResolve(NULL, "\\Programs\\Mozilla Firefox\\core\\firefox.exe");
    if (!exe) { netsurf_launch(); return; }
    AppPhaseNote("launch-begin", "firefox.exe");
    if (!UmSpawnDetached(exe, "\"C:\\Programs\\Mozilla Firefox\\core\\firefox.exe\"", exe->parent))
        kprintf("[APPS] Cannot start Firefox: out of memory\n");
    else
        AppPhaseNote("launch-spawned", "firefox.exe");
}

/* Task Manager is a Windows program (userland/programs/taskmgr.c) */
static void taskmgr_launch(void)
{
    RamNode *exe = RamfsResolve(NULL, "\\Windows\\System32\\taskmgr.exe");
    if (!exe || !UmSpawnDetached(exe, "taskmgr", exe->parent))
        kprintf("[APPS] Cannot start Task Manager: %s\n", exe ? "out of memory" : "not installed");
}

void AppLaunch(AppId id)
{
    const AppInfo *a = AppGetInfo(id);
    AppPhaseNote("launch", a->name);
    note_recent(id);
    if (!a->multi) {
        WND *w = WmFindApp(id);
        if (w) { WmSetActive(w); return; }
    }
    switch (id) {
    case APP_TERMINAL: TerminalOpen(); break;
    case APP_EXPLORER: ExplorerOpen(NULL); break;
    case APP_NOTEPAD:  NotepadOpen(NULL); break;
    case APP_SETTINGS: SettingsOpen(); break;
    case APP_CALENDAR: CalendarOpen(); break;
    case APP_NETSURF:  netsurf_launch(); break;
    case APP_FIREFOX:  firefox_launch(); break;
    case APP_PHOTOS:   PhotosOpen(NULL); break;
    case APP_MEDIAPLAYER: MediaPlayerOpen(NULL); break;
    case APP_STORE:    StoreOpen(); break;
    case APP_SETUP:    SetupOpen(); break;
    case APP_WELCOME:  WelcomeOpen(); break;
    case APP_TASKMGR:  taskmgr_launch(); break;
    default:           PlaceholderOpen(id); break;
    }
}

void AppActivate(AppId id)
{
    WND *w = WmFindApp(id);
    if (!w)                                   AppLaunch(id);
    else if (w->active && !w->minimized)      WmMinimize(w);
    else                                      WmSetActive(w);
}

bool AppByName(const char *name, AppId *out)
{
    static const struct { const char *cmd; AppId id; } names[] = {
        { "terminal", APP_TERMINAL },            /* "cmd" runs cmd.exe */
        { "explorer", APP_EXPLORER }, { "files", APP_EXPLORER },
        { "notepad",  APP_NOTEPAD  },
        { "settings", APP_SETTINGS }, { "control", APP_SETTINGS },
        { "calendar", APP_CALENDAR }, { "clock", APP_CALENDAR },
        { "browser",  APP_FIREFOX  },    /* "netsurf" itself runs the program */
        { "photos",   APP_PHOTOS   }, { "pictures", APP_PHOTOS },
        { "media",    APP_MEDIAPLAYER }, { "player", APP_MEDIAPLAYER }, { "mediaplayer", APP_MEDIAPLAYER },
        { "store",    APP_STORE    }, { "appstore", APP_STORE },
        { "setup",    APP_SETUP    }, { "installer", APP_SETUP },
        { "welcome",  APP_WELCOME  }, { "oobe", APP_WELCOME },
        { "taskmgr",  APP_TASKMGR  }, { "taskmanager", APP_TASKMGR },
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *a = names[i].cmd, *b = name;
        while (*a && (*b | 0x20) == *a) { a++; b++; }
        if (!*a && !*b) { *out = names[i].id; return true; }
    }
    return false;
}

static bool title_icon(const WND *w, int x, int y, int size)
{
    if (w->app < 0 && !w->program[0]) return false;
    AppDrawWindowIcon(w, x, y, size);
    return true;
}

void AppInit(void)
{
    WmSetIconPainter(title_icon);
}

/* -----------------------------------------------------------------------
 * Recent documents and folders (kept as paths: nodes may be deleted)
 * ----------------------------------------------------------------------- */
#define RECENT_FILES 8
static char g_recent_files[RECENT_FILES][RAMFS_PATH_MAX];
static int  g_recent_files_n;

void AppNoteRecentFile(RamNode *node)
{
    if (!node || node == RamfsRoot()) return;
    char path[RAMFS_PATH_MAX];
    RamfsPath(node, path, sizeof(path));
    int i = 0;
    while (i < g_recent_files_n && strcmp(g_recent_files[i], path)) i++;
    if (i == g_recent_files_n && g_recent_files_n < RECENT_FILES) g_recent_files_n++;
    if (i == RECENT_FILES) i = RECENT_FILES - 1;
    for (; i > 0; i--) memcpy(g_recent_files[i], g_recent_files[i - 1], RAMFS_PATH_MAX);
    memcpy(g_recent_files[0], path, RAMFS_PATH_MAX);
}

int AppRecentFiles(RamNode **out, int max)
{
    int n = 0;
    for (int i = 0; i < g_recent_files_n && n < max; i++) {
        RamNode *node = RamfsResolve(NULL, g_recent_files[i]);
        if (node) out[n++] = node;
    }
    return n;
}

void AppOpenFolder(RamNode *dir)
{
    if (dir) AppNoteRecentFile(dir);
    ExplorerOpen(dir);
}

static bool has_ext(const char *name, const char *ext)     /* case-insensitive */
{
    size_t n = strlen(name), e = strlen(ext);
    if (n < e) return false;
    for (size_t i = 0; i < e; i++)
        if ((name[n - e + i] | 0x20) != (ext[i] | 0x20)) return false;
    return true;
}

typedef enum { FT_OTHER, FT_TEXT, FT_ICON, FT_PNG, FT_EXE, FT_DLL, FT_CURSOR, FT_MSI, FT_APPX, FT_LINK, FT_MEDIA } FileType;

static FileType file_type(const RamNode *f)
{
    if (!f || f->dir) return FT_OTHER;
    if (has_ext(f->name, ".ico")) return FT_ICON;
    if (has_ext(f->name, ".cur")) return FT_CURSOR;
    if (has_ext(f->name, ".png")) return FT_PNG;
    if (has_ext(f->name, ".exe") || has_ext(f->name, ".com")) return FT_EXE;     /* (a DOS .COM runs in ntvdm.exe) */
    if (has_ext(f->name, ".dll")) return FT_DLL;
    if (has_ext(f->name, ".msi")) return FT_MSI;
    if (has_ext(f->name, ".msix") || has_ext(f->name, ".appx")) return FT_APPX;
    if (has_ext(f->name, ".lnk")) return FT_LINK;
    if (has_ext(f->name, ".wav") || has_ext(f->name, ".mp3") || has_ext(f->name, ".mp4"))
        return FT_MEDIA;
    if (has_ext(f->name, ".txt") || has_ext(f->name, ".md") || has_ext(f->name, ".log") ||
        has_ext(f->name, ".ini") || has_ext(f->name, ".c") || has_ext(f->name, ".h"))
        return FT_TEXT;
    return FT_OTHER;
}

const char *AppFileTypeName(const RamNode *f)
{
    if (!f) return "";
    if (f->dir) return "File folder";
    switch (file_type(f)) {
    case FT_ICON:   return "Icon";
    case FT_CURSOR: return "Cursor";
    case FT_PNG:    return "PNG image";
    case FT_EXE:    return "Application";
    case FT_DLL:    return "Application extension";
    case FT_MSI:    return "Windows Installer Package";
    case FT_APPX:   return "App Package";
    case FT_LINK:   return "Shortcut";
    case FT_TEXT:   return "Text Document";
    case FT_MEDIA:
        if (has_ext(f->name, ".wav")) return "WAV audio";
        if (has_ext(f->name, ".mp3")) return "MP3 audio";
        return "MP4 video";
    default:        return "File";
    }
}

/* -----------------------------------------------------------------------
 * Shortcuts (.lnk, the Windows format: shell32's IShellLink writes them)
 * ----------------------------------------------------------------------- */
static UINT32 rd32le(const UINT8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (UINT32)p[3] << 24; }
static UINT16 rd16le(const UINT8 *p) { return (UINT16)(p[0] | p[1] << 8); }

/* UTF-16 (n units, or up to a NUL if n < 0) -> UTF-8, bounded */
static void u16_to_utf8(const UINT8 *s, int n, const UINT8 *end, char *out, int cap)
{
    int o = 0;
    for (int i = 0; (n < 0 || i < n) && s + 2 <= end; i++, s += 2) {
        UINT32 c = rd16le(s);
        if (n < 0 && !c) break;
        if (c >= 0xD800 && c < 0xDC00 && s + 4 <= end) {
            UINT32 lo = rd16le(s + 2);
            if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); s += 2; i++; }
        }
        int need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (o + need >= cap) break;
        if (need == 1) out[o++] = (char)c;
        else if (need == 2) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (need == 3) { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = '\0';
}

static const UINT8 *lnk_string(const UINT8 *p, const UINT8 *end, bool wide, char *out, int cap)
{
    if (out) out[0] = '\0';
    if (p + 2 > end) return end;
    UINT16 n = rd16le(p);
    p += 2;
    UINT32 bytes = wide ? 2u * n : n;
    if (p + bytes > end) return end;
    if (out) {
        if (wide) u16_to_utf8(p, n, end, out, cap);
        else { int k = n < cap - 1 ? n : cap - 1; memcpy(out, p, (size_t)k); out[k] = '\0'; }
    }
    return p + bytes;
}

bool AppLinkRead(const RamNode *lnk, AppLink *out)
{
    memset(out, 0, sizeof(*out));
    if (!lnk || lnk->dir || !RamfsLoad((RamNode *)lnk) || !lnk->data || lnk->size < 0x4C) return false;
    const UINT8 *p = (const UINT8 *)lnk->data, *end = p + lnk->size;
    static const UINT8 clsid[16] = { 0x01, 0x14, 0x02, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
    if (rd32le(p) != 0x4C || memcmp(p + 4, clsid, 16)) return false;
    UINT32 flags = rd32le(p + 0x14);
    p += 0x4C;
    if ((flags & 0x01) && p + 2 <= end) p += 2 + rd16le(p);             /* LinkTargetIDList */
    if ((flags & 0x02) && p + 0x1C <= end) {                             /* LinkInfo */
        UINT32 li = rd32le(p), hdr = rd32le(p + 4), lf = rd32le(p + 8);
        if (li >= 0x1C && p + li <= end && (lf & 1)) {
            UINT32 base = rd32le(p + 0x10), suffix = rd32le(p + 0x18);
            if (hdr >= 0x24 && rd32le(p + 0x1C) && rd32le(p + 0x1C) < li) {
                u16_to_utf8(p + rd32le(p + 0x1C), -1, p + li, out->target, sizeof(out->target));
            } else if (base < li) {
                const char *b = (const char *)p + base;
                int k = 0;
                while (k < (int)sizeof(out->target) - 1 && (const UINT8 *)b + k < p + li && b[k]) { out->target[k] = b[k]; k++; }
                out->target[k] = '\0';
                if (suffix && suffix < li) {
                    const char *x = (const char *)p + suffix;
                    while (k < (int)sizeof(out->target) - 1 && (const UINT8 *)x < p + li && *x) out->target[k++] = *x++;
                    out->target[k] = '\0';
                }
            }
        }
        p += li;
    }
    bool wide = (flags & 0x80) != 0;
    if (flags & 0x04) p = lnk_string(p, end, wide, out->description, sizeof(out->description));
    if (flags & 0x08) p = lnk_string(p, end, wide, NULL, 0);
    if (flags & 0x10) p = lnk_string(p, end, wide, out->workdir, sizeof(out->workdir));
    if (flags & 0x20) p = lnk_string(p, end, wide, out->args, sizeof(out->args));
    return out->target[0] != '\0';
}

/* A Windows path ("C:\...", "D:\...") as a node */
static RamNode *resolve_win_path(const char *path)
{
    if (!path || !path[0]) return NULL;
    return RamfsResolve(NULL, path);
}

RamNode *AppLinkTarget(const RamNode *lnk)
{
    AppLink l;
    return AppLinkRead(lnk, &l) ? resolve_win_path(l.target) : NULL;
}

/* A GUI program (PE subsystem 2) starts on its own, as Explorer starts
 * it on Windows: no Terminal window opens beside it (only console
 * programs get one).  False if @exe is not a GUI program or did not start */
static bool run_gui_program(RamNode *exe, const char *cmd, RamNode *cwd)
{
    if (!UmIsGuiProgram(exe)) return false;
    if (!UmSpawnDetached(exe, cmd, cwd)) {
        kprintf("[APPS] %s: not enough memory to start it\n", exe->name);
        return false;
    }
    kprintf("[APPS] %s: a GUI program, started without a console\n", exe->name);
    return true;
}

/* Open what a shortcut points at: a program runs with the shortcut's
 * arguments in its working folder; a folder or document opens */
static void open_link(RamNode *lnk)
{
    AppLink l;
    if (!AppLinkRead(lnk, &l)) { NotepadOpen(lnk); return; }
    RamNode *t = resolve_win_path(l.target);
    if (!t) { kprintf("[APPS] %s: the shortcut's target %s is missing\n", lnk->name, l.target); return; }
    if (t->dir) { AppOpenFolder(t); return; }
    if (file_type(t) != FT_EXE) { AppOpenFile(t); return; }
    int app = AppForProgram(t->name);
    if (app >= 0 && app != APP_FIREFOX) { AppLaunch((AppId)app); return; }
    char cmd[RAMFS_PATH_MAX + sizeof(l.args) + 8];
    ksnprintf(cmd, sizeof(cmd), "\"%s\"%s%s", l.target, l.args[0] ? " " : "", l.args);
    RamNode *dir = resolve_win_path(l.workdir);
    if (run_gui_program(t, cmd, dir && dir->dir ? dir : t->parent)) return;
    TerminalRun(cmd, dir && dir->dir ? dir : t->parent);
}

void AppOpenFile(RamNode *file)
{
    if (!file) { NotepadOpen(NULL); return; }
    AppNoteRecentFile(file);
    switch (file_type(file)) {
    case FT_LINK:
        open_link(file);
        break;
    case FT_ICON: case FT_CURSOR: case FT_PNG:
        PhotosOpen(file);
        break;
    case FT_MEDIA:
        MediaPlayerOpen(file);
        break;
    case FT_EXE:
        AppRunProgram(file, file->name);
        break;
    case FT_MSI:
        AppRunMsi(file);
        break;
    case FT_APPX:
        AppRunAppx(file);
        break;
    default:
        NotepadOpen(file);
        break;
    }
}

/* -----------------------------------------------------------------------
 * File and program icons (.ico files, icons in .exe/.dll resources, PNG
 * thumbnails), decoded once and cached by file.  Only the desktop thread
 * uses the cache, and program threads change files only under the desktop
 * lock, so nothing changes under a drawing call.
 * ----------------------------------------------------------------------- */
#define ICON_CACHE 48
static struct {
    const RamNode *node;          /* compared, never dereferenced */
    UINT64         mtime;         /* the file's write time and size when decoded */
    UINT32         size;
    GdiIcon       *icon;          /* NULL: the file has no usable icon */
    UINT32         used;
} g_icache[ICON_CACHE];
static UINT32 g_icache_clock;

GdiIcon *AppFileIcon(RamNode *f)
{
    FileType t = file_type(f);
    if (t != FT_ICON && t != FT_CURSOR && t != FT_PNG && t != FT_EXE && t != FT_DLL) return NULL;
    int slot = -1, lru = 0;
    for (int i = 0; i < ICON_CACHE; i++) {
        if (g_icache[i].node == f) { slot = i; break; }
        if (g_icache[i].used < g_icache[lru].used) lru = i;
    }
    if (slot >= 0 && g_icache[slot].mtime == f->mtime && g_icache[slot].size == f->size) {   /* (its contents may be on the data disk) */
        g_icache[slot].used = ++g_icache_clock;
        return g_icache[slot].icon;
    }
    if (slot < 0) slot = lru;                 /* evict the least recently used */
    IconFree(g_icache[slot].icon);
    GdiIcon *ic = NULL;
    if (f->size && RamfsLoad(f) && f->data) {
        if (t == FT_PNG)                   ic = IconFromPng(f->data, f->size);
        else if (t == FT_EXE || t == FT_DLL) ic = IconFromPe(f->data, f->size);
        else                               ic = IconLoad(f->data, f->size);
    }
    g_icache[slot].node = f;
    g_icache[slot].mtime = f->mtime;
    g_icache[slot].size = f->size;
    g_icache[slot].icon = ic;
    g_icache[slot].used = ++g_icache_clock;
    return ic;
}

/* C:\Programs\NAME\FILE or C:\Programs\FILE */
static RamNode *program_file(const char *base, const char *ext)
{
    char path[RAMFS_PATH_MAX];
    ksnprintf(path, sizeof(path), "\\Programs\\%s\\%s%s", base, base, ext);
    RamNode *n = RamfsResolve(NULL, path);
    if (!n) {
        ksnprintf(path, sizeof(path), "\\Programs\\%s%s", base, ext);
        n = RamfsResolve(NULL, path);
    }
    return n && !n->dir ? n : NULL;
}

GdiIcon *AppProgramIcon(const char *name)
{
    char base[RAMFS_NAME_MAX];
    if (!name || !*name) return NULL;
    if (strchr(name, '\\')) {                         /* a full path: the program there, else by its name */
        RamNode *f = RamfsResolve(NULL, name);
        GdiIcon *ic = f && !f->dir ? AppFileIcon(f) : NULL;
        if (ic) return ic;
        name = strrchr(name, '\\') + 1;
    }
    strncpy(base, name, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    size_t n = strlen(base);
    if (n > 4 && has_ext(base, ".exe")) base[n - 4] = '\0';
    GdiIcon *ic = AppFileIcon(program_file(base, ".ico"));   /* NAME.ico beside it */
    if (!ic) ic = AppFileIcon(program_file(base, ".exe"));   /* else the program's own */
    return ic;
}

void AppDrawWindowIcon(const WND *w, int x, int y, int size)
{
    if (w->app >= 0) { AppDrawIcon((AppId)w->app, x, y, size); return; }
    AppDrawProgramIcon(w->program[0] ? w->program : w->title, x, y, size);
}

void AppDrawNodeIcon(RamNode *f, int x, int y, int size)
{
    if (!f) return;
    if (f->dir) { AppDrawFolderKindIcon(AppFolderKind(f), x, y, size); return; }
    if (file_type(f) == FT_LINK) {                       /* a shortcut looks like its target */
        RamNode *t = AppLinkTarget(f);
        if (t && t != f && file_type(t) != FT_LINK) { AppDrawNodeIcon(t, x, y, size); return; }
    }
    if (IconDraw(AppFileIcon(f), x, y, size)) return;
    if (file_type(f) == FT_EXE) AppDrawProgramIcon(f->name, x, y, size);
    else                        AppDrawFileIcon(x, y, size);
}

/* -----------------------------------------------------------------------
 * Windows programs
 * ----------------------------------------------------------------------- */
static bool name_is(const char *a, const char *b)       /* case-insensitive */
{
    while (*a && *b && (*a | 0x20) == (*b | 0x20)) { a++; b++; }
    return !*a && !*b;
}

int AppForProgram(const char *exe_name)
{
    if (exe_name && (name_is(exe_name, "firefox.exe") || name_is(exe_name, "firefox")))
        return APP_FIREFOX;
    if (exe_name && (name_is(exe_name, "netsurf.exe") || name_is(exe_name, "netsurf")))
        return APP_NETSURF;
    if (exe_name && (name_is(exe_name, "taskmgr.exe") || name_is(exe_name, "taskmgr")))
        return APP_TASKMGR;
    return -1;
}

/* Programs directly in C:\Programs are found by name from anywhere;
 * others (including ones in a folder of their own under C:\Programs, as
 * installers and the App Store put them) run from their own folder */
static bool in_programs(const RamNode *n)
{
    return n->parent && n->parent == RamfsResolve(NULL, "\\Programs");
}

/* Install a Windows Installer package: msiexec /i, on its own */
bool AppRunMsi(RamNode *msi)
{
    RamNode *exe = RamfsResolve(NULL, "\\Windows\\System32\\msiexec.exe");
    if (!exe || !msi) return false;
    char path[RAMFS_PATH_MAX], cmd[RAMFS_PATH_MAX + 32];
    RamfsPath(msi, path, sizeof(path));
    ksnprintf(cmd, sizeof(cmd), "msiexec /i \"%s\"", path);
    /* (installing for the machine: UAC asks, as Windows' installer service does) */
    return UmSpawnDetachedElevated(exe, cmd, msi->parent);
}

/* Install an app package (.msix, .appx): appx.exe as administrator (UAC
 * asks: it writes C:\Programs\WindowsApps), in a Terminal that shows what
 * it installed (or why it would not) */
bool AppRunAppx(RamNode *pkg)
{
    if (!pkg || !RamfsResolve(NULL, "\\Windows\\System32\\appx.exe")) return false;
    char path[RAMFS_PATH_MAX], cmd[RAMFS_PATH_MAX + 32];
    RamfsPath(pkg, path, sizeof(path));
    ksnprintf(cmd, sizeof(cmd), "sudo appx install \"%s\"", path);
    TerminalRun(cmd, pkg->parent);
    return true;
}

void AppRunProgram(RamNode *exe, const char *cmdline)
{
    if (!exe) return;
    int app = AppForProgram(exe->name);
    if (app >= 0 && app != APP_FIREFOX) { AppLaunch((AppId)app); return; }
    /* A GUI program on its own, by its full path, in its own folder (as
     * Explorer starts it); a console program in a Terminal, its console */
    char path[RAMFS_PATH_MAX], cmd[RAMFS_PATH_MAX + 4];
    RamfsPath(exe, path, sizeof(path));
    ksnprintf(cmd, sizeof(cmd), "\"%s\"", path);
    if (run_gui_program(exe, cmd, exe->parent)) return;
    kprintf("[APPS] %s: a console program, in a Terminal\n", exe->name);
    TerminalRun(cmdline && *cmdline ? cmdline : exe->name, in_programs(exe) ? NULL : exe->parent);
}

WND *AppCreateWindow(AppId id, const char *title, int client_w, int client_h,
                     GdiColor client_bg)
{
    static int cascade;
    GdiRect work = WmWorkArea();
    int w = client_w + 2, h = client_h + WM_TITLEBAR_H + 1;
    if (w > work.w - 40) w = work.w - 40;
    if (h > work.h - 40) h = work.h - 40;
    /* The first of the 8 cascade steps whose top edge no open window has
     * (closed windows give their step back, so the same windows open in
     * the same places however many came and went before); all 8 taken:
     * the next step round */
    WND *open[WM_MAX_WINDOWS];
    int nopen = WmListWindows(open, WM_MAX_WINDOWS);
    int x = 0, y = 0, step = -1;
    for (int s = 0; s <= 8; s++) {
        int k = s < 8 ? s : cascade % 8;
        x = work.x + (work.w - w) / 2 - 120 + k * 32;
        y = work.y + 30 + k * 28;
        if (x < work.x + 10) x = work.x + 10;
        if (x + w > work.x + work.w) x = work.x + work.w - w;
        if (y + h > work.y + work.h) y = work.y + work.h - h;
        if (s == 8) break;
        bool taken = false;
        for (int i = 0; i < nopen && !taken; i++) {
            const GdiRect *f = open[i]->maximized || open[i]->snapped ? &open[i]->restore : &open[i]->frame;
            taken = f->y == y;
        }
        if (!taken) { step = k; break; }
    }
    cascade = step >= 0 ? step + 1 : cascade + 1;

    const AppInfo *a = AppGetInfo(id);
    UINT32 style = (id == APP_CALENDAR || !a->builtin) ? WS_TOOLWINDOW : WS_OVERLAPPED;
    if (id == APP_CALENDAR) style |= WS_MINMAXBTN;
    WND *wnd = WmCreateWindow(title, RECT(x, y, w, h), style, client_bg,
                              a->color, NULL, NULL);
    if (wnd) wnd->app = id;
    return wnd;
}

/* -----------------------------------------------------------------------
 * UI helpers
 * ----------------------------------------------------------------------- */
bool UiHit(GdiRect r, int x, int y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

void UiButton(GdiRect r, const char *label, bool primary)
{
    /* the same flat style as Explorer's command bar: rounded, no hard
     * outline, a faint light edge */
    GdiRoundRect(r, 6, primary ? UI_ACCENT : UI_CARD, GDI_TRANSPARENT);
    if (!primary) GdiRoundBorderAlpha(r, 6, GDI_WHITE, 18);
    GdiTextCenter(r.x, r.y + (r.h - GDI_FONT_H) / 2, r.w, label,
                  primary ? GDI_BLACK : UI_TEXT);
}

/* Scroll bars: the geometry is user32's (userland/user32/scroll.c), the
 * colours the dark theme's */
#define SB_DELAY  35                      /* ticks before a held part repeats (350 ms) */
#define SB_REPEAT 5                       /* and between repeats (50 ms) */

typedef struct { int len, a, t0, t1, th0, th1; } SbGeo;   /* along the bar */

static int sb_maxpos(const UiScroll *s) { int m = s->max - s->page; return m > 0 ? m : 0; }

static SbGeo sb_geo(const UiScroll *s)
{
    SbGeo g;
    int th = s->vert ? s->r.w : s->r.h;
    g.len = s->vert ? s->r.h : s->r.w;
    g.a = g.len < 2 * th ? g.len / 2 : th;
    g.t0 = g.a; g.t1 = g.len - g.a;
    g.th0 = g.th1 = 0;
    int track = g.t1 - g.t0;
    if (track < 8 || s->max <= 0) return g;
    int tl = (int)((INT64)track * s->page / s->max);
    if (tl < 16) tl = 16;
    if (tl > track) tl = track;
    int mp = sb_maxpos(s);
    g.th0 = g.t0 + (mp ? (int)((INT64)(track - tl) * s->pos / mp) : 0);
    g.th1 = g.th0 + tl;
    return g;
}

static int sb_part(const UiScroll *s, int x, int y)
{
    if (!UiHit(s->r, x, y)) return UI_SB_NONE;
    SbGeo g = sb_geo(s);
    int p = s->vert ? y - s->r.y : x - s->r.x;
    if (p < g.t0) return UI_SB_UP;
    if (p >= g.t1) return UI_SB_DOWN;
    if (g.th1 == g.th0) return p < g.len / 2 ? UI_SB_PAGEUP : UI_SB_PAGEDOWN;
    return p < g.th0 ? UI_SB_PAGEUP : p < g.th1 ? UI_SB_THUMB : UI_SB_PAGEDOWN;
}

void UiScrollTo(UiScroll *s, int pos)
{
    int mp = sb_maxpos(s);
    s->pos = pos < 0 ? 0 : pos > mp ? mp : pos;
}

void UiScrollSet(UiScroll *s, int max, int page)
{
    s->max = max < 0 ? 0 : max;
    s->page = page < 1 ? 1 : page;
    UiScrollTo(s, s->pos);
}

bool UiScrollNeeded(const UiScroll *s) { return s->max > s->page; }

static void sb_step(UiScroll *s, int part)
{
    int line = s->line > 0 ? s->line : 1;
    switch (part) {
    case UI_SB_UP:       UiScrollTo(s, s->pos - line); break;
    case UI_SB_DOWN:     UiScrollTo(s, s->pos + line); break;
    case UI_SB_PAGEUP:   UiScrollTo(s, s->pos - s->page); break;
    case UI_SB_PAGEDOWN: UiScrollTo(s, s->pos + s->page); break;
    }
}

static void sb_arrow(GdiRect a, int dir, GdiColor col)   /* dir: 0 up, 1 down, 2 left, 3 right */
{
    int cx = a.x + a.w / 2, cy = a.y + a.h / 2;
    GdiPoint p[3];
    if (dir == 0)      { p[0] = GDI_PT(cx - 4, cy + 2); p[1] = GDI_PT(cx + 4, cy + 2); p[2] = GDI_PT(cx, cy - 2); }
    else if (dir == 1) { p[0] = GDI_PT(cx - 4, cy - 2); p[1] = GDI_PT(cx + 4, cy - 2); p[2] = GDI_PT(cx, cy + 2); }
    else if (dir == 2) { p[0] = GDI_PT(cx + 2, cy - 4); p[1] = GDI_PT(cx + 2, cy + 4); p[2] = GDI_PT(cx - 2, cy); }
    else               { p[0] = GDI_PT(cx - 2, cy - 4); p[1] = GDI_PT(cx - 2, cy + 4); p[2] = GDI_PT(cx + 2, cy); }
    GdiFillPolygon(p, 3, col);
}

void UiScrollDraw(UiScroll *s, GdiRect r, GdiRect c)
{
    if (!UiScrollNeeded(s)) { s->r = RECT(0, 0, 0, 0); s->held = UI_SB_NONE; return; }
    s->r = r;
    SbGeo g = sb_geo(s);
    GdiRect sr = RECT(r.x + c.x, r.y + c.y, r.w, r.h);
    GdiFillRect(sr, GDI_C(0x2C, 0x2C, 0x2C));
    GdiRect a1, a2, th;
    if (s->vert) {
        a1 = RECT(sr.x, sr.y, sr.w, g.a);
        a2 = RECT(sr.x, sr.y + g.len - g.a, sr.w, g.a);
        th = RECT(sr.x + 4, sr.y + g.th0 + 1, sr.w - 8, g.th1 - g.th0 - 2);
    } else {
        a1 = RECT(sr.x, sr.y, g.a, sr.h);
        a2 = RECT(sr.x + g.len - g.a, sr.y, g.a, sr.h);
        th = RECT(sr.x + g.th0 + 1, sr.y + 4, g.th1 - g.th0 - 2, sr.h - 8);
    }
    if (s->held == UI_SB_UP)   GdiFillRect(a1, UI_HOVER);
    if (s->held == UI_SB_DOWN) GdiFillRect(a2, UI_HOVER);
    sb_arrow(a1, s->vert ? 0 : 2, s->held == UI_SB_UP ? UI_TEXT : s->pos > 0 ? UI_TEXT2 : UI_TEXT3);
    sb_arrow(a2, s->vert ? 1 : 3, s->held == UI_SB_DOWN ? UI_TEXT : s->pos < sb_maxpos(s) ? UI_TEXT2 : UI_TEXT3);
    if (g.th1 > g.th0)
        GdiRoundRect(th, 4, s->held == UI_SB_THUMB ? GDI_C(0xA0, 0xA0, 0xA0) : GDI_C(0x6E, 0x6E, 0x6E), GDI_TRANSPARENT);
}

bool UiScrollMouse(UiScroll *s, WmMouseMsg msg, int x, int y)
{
    if (msg == WM_MOUSE_DOWN || msg == WM_MOUSE_DBLCLK) {   /* (quick clicks on an arrow are double clicks) */
        if (!UiScrollNeeded(s) || !s->r.w) return false;
        int part = sb_part(s, x, y);
        if (part == UI_SB_NONE) return false;
        s->held = part;
        s->px = x; s->py = y;
        if (part == UI_SB_THUMB) {
            s->grab = (s->vert ? y - s->r.y : x - s->r.x) - sb_geo(s).th0;
        } else {
            sb_step(s, part);
            s->next = sched_ticks() + SB_DELAY;
        }
        return true;
    }
    if (s->held == UI_SB_NONE) return false;
    if (msg == WM_MOUSE_MOVE) {
        s->px = x; s->py = y;
        if (s->held == UI_SB_THUMB) {
            SbGeo g = sb_geo(s);
            int track = g.t1 - g.t0, tl = g.th1 - g.th0;
            int p = (s->vert ? y - s->r.y : x - s->r.x) - s->grab - g.t0;
            if (track > tl) UiScrollTo(s, (int)(((INT64)p * sb_maxpos(s) + (track - tl) / 2) / (track - tl)));
        }
        return true;
    }
    if (msg == WM_MOUSE_UP) {
        s->held = UI_SB_NONE;
        return true;
    }
    return false;
}

bool UiScrollTick(UiScroll *s)
{
    if (s->held == UI_SB_NONE || s->held == UI_SB_THUMB || sched_ticks() < s->next) return false;
    s->next = sched_ticks() + SB_REPEAT;
    if (sb_part(s, s->px, s->py) != s->held) return false;   /* (the pointer left it, or the thumb reached it) */
    int was = s->pos;
    sb_step(s, s->held);
    return s->pos != was;
}

void AppFormatSize(UINT64 bytes, char *buf, int cap)
{
    if (bytes < 1024) {
        ksnprintf(buf, (size_t)cap, "%u bytes", (unsigned)bytes);
    } else if (bytes < 1024 * 1024) {
        unsigned tenths = (unsigned)((bytes * 10 + 512) / 1024);
        ksnprintf(buf, (size_t)cap, "%u.%u KB", tenths / 10, tenths % 10);
    } else if (bytes < UINT64_C(1024) * 1024 * 1024) {
        unsigned tenths = (unsigned)((bytes * 10 + 512 * 1024) / (1024 * 1024));
        ksnprintf(buf, (size_t)cap, "%u.%u MB", tenths / 10, tenths % 10);
    } else {
        unsigned tenths = (unsigned)((bytes * 10 + 512 * 1024 * 1024) / (UINT64_C(1024) * 1024 * 1024));
        ksnprintf(buf, (size_t)cap, "%u.%u GB", tenths / 10, tenths % 10);
    }
}

/* (Free space on drives D:, ... comes from the volume's writer when there is one) */
extern UINT64 RamfsDriveFree(const RamNode *n) __attribute__((weak));

void AppDriveSpace(RamNode *n, UINT64 *total, UINT64 *free)
{
    *total = *free = 0;
    while (n && n->parent) n = n->parent;
    if (!n || n == RamfsRoot()) {                  /* drive C: lives in memory */
        uint64_t t = 0, f = 0, u = 0;
        pmm_stats(&t, &f, &u);
        *total = t * 4096; *free = f * 4096;
        return;
    }
    RamfsDriveInfo(n, NULL, NULL, total);
    if (RamfsDriveFree) *free = RamfsDriveFree(n);
}

void AppCpuName(char *buf, int cap)
{
    if (!buf || cap <= 0) return;
    buf[0] = '\0';
    if (cpuid(0x80000000u, 0).eax < 0x80000004u) {
        ksnprintf(buf, (size_t)cap, "x86-64 processor");
        return;
    }
    char brand[49];
    for (UINT32 i = 0; i < 3; i++) {
        CpuidResult r = cpuid(0x80000002u + i, 0);
        memcpy(brand + i * 16 + 0,  &r.eax, 4);
        memcpy(brand + i * 16 + 4,  &r.ebx, 4);
        memcpy(brand + i * 16 + 8,  &r.ecx, 4);
        memcpy(brand + i * 16 + 12, &r.edx, 4);
    }
    brand[48] = '\0';
    const char *p = brand;
    while (*p == ' ') p++;                       /* brand is left-padded */
    ksnprintf(buf, (size_t)cap, "%s", p);
}

void AppUptime(char *buf, int cap)
{
    UINT64 s = sched_ticks() / 100;
    unsigned h = (unsigned)(s / 3600), m = (unsigned)((s / 60) % 60), sec = (unsigned)(s % 60);
    if (h) ksnprintf(buf, (size_t)cap, "%uh %02um %02us", h, m, sec);
    else   ksnprintf(buf, (size_t)cap, "%um %02us", m, sec);
}

/* -----------------------------------------------------------------------
 * Icons
 * ----------------------------------------------------------------------- */
/* Point at (x + s*px/100, y + s*py/100) in 1/16 logical px */
static GdiPoint pt(int x, int y, int s, int px, int py)
{
    return (GdiPoint){ x * 16 + s * 16 * px / 100, y * 16 + s * 16 * py / 100 };
}

/* -----------------------------------------------------------------------
 * The NovaOS icon style: one design language everywhere
 *
 *   - apps are rounded-square tiles (corner radius 22% of the size) with a
 *     top-to-bottom gradient and a white line glyph;
 *   - folders, documents and "This PC" are flat, two-tone shapes with the
 *     same proportional corner radius;
 *   - UI glyphs (sidebar, tray, toolbars) are single-colour line drawings.
 * Every line is 8% of the icon size thick (at least 1.4 px), with round
 * caps and joins, so icons of any size have the same visual weight.
 * Shapes are given in percent of the icon size.
 * ----------------------------------------------------------------------- */
typedef struct { signed char x, y; } P;

static int stroke_w(int s)                       /* 1/16 logical px */
{
    int w = s * 16 * 8 / 100;
    return w < 22 ? 22 : w;
}

static void poly(const P *p, int n, bool closed, int x, int y, int s, GdiColor c)
{
    int w = stroke_w(s);
    for (int i = 0; i + 1 < n; i++)
        GdiLine(pt(x, y, s, p[i].x, p[i].y), pt(x, y, s, p[i + 1].x, p[i + 1].y), w, c);
    if (closed && n > 2)
        GdiLine(pt(x, y, s, p[n - 1].x, p[n - 1].y), pt(x, y, s, p[0].x, p[0].y), w, c);
}

/* A circle (or ellipse: rx != ry) as a closed 24-sided outline */
static void ring(int x, int y, int s, int cx, int cy, int rx, int ry, GdiColor c)
{
    static const signed char cs[24] = { 100, 97, 87, 71, 50, 26, 0, -26, -50, -71, -87, -97,
                                        -100, -97, -87, -71, -50, -26, 0, 26, 50, 71, 87, 97 };
    int w = stroke_w(s);
    for (int i = 0; i < 24; i++) {
        int j = (i + 1) % 24;
        GdiPoint a = { x * 16 + s * 16 * (cx * 100 + rx * cs[i]) / 10000,
                       y * 16 + s * 16 * (cy * 100 + ry * cs[(i + 18) % 24]) / 10000 };
        GdiPoint b = { x * 16 + s * 16 * (cx * 100 + rx * cs[j]) / 10000,
                       y * 16 + s * 16 * (cy * 100 + ry * cs[(j + 18) % 24]) / 10000 };
        GdiLine(a, b, w, c);
    }
}

static void tile(int x, int y, int s, GdiColor top, GdiColor bot)
{
    GdiRoundGradV(RECT(x, y, s, s), s * 22 / 100, top, bot);
}

static GdiColor lighten(GdiColor c, int t) { return GdiLerp(c, GDI_WHITE, t); }

static void letter_tile(const AppInfo *a, int x, int y, int s)
{
    tile(x, y, s, lighten(a->color, 40), a->color);
    if (a->label[0]) {
        GdiColor fg = (a->color == GDI_WHITE) ? GDI_BLACK : GDI_WHITE;
        GdiTextCenter(x, y + (s - GDI_FONT_H) / 2, s, a->label, fg);
    }
}

static const P G_FOLDER[] = { {18,30}, {18,74}, {82,74}, {82,38}, {50,38}, {43,30} };
static const P G_PAGE[]   = { {28,16}, {28,84}, {72,84}, {72,32}, {56,16} };
static const P G_FOLD[]   = { {56,16}, {56,32}, {72,32} };

void AppDrawGlyph(Glyph g, int x, int y, int s, GdiColor c)
{
    switch (g) {
    case GL_PC: {
        static const P scr[] = { {12,20}, {88,20}, {88,66}, {12,66} };
        static const P stand[] = { {50,66}, {50,80} }, base[] = { {32,82}, {68,82} };
        poly(scr, 4, true, x, y, s, c); poly(stand, 2, false, x, y, s, c); poly(base, 2, false, x, y, s, c);
        break; }
    case GL_DOCUMENTS: case GL_FILE: {
        static const P l1[] = { {40,52}, {60,52} }, l2[] = { {40,66}, {60,66} };
        poly(G_PAGE, 5, true, x, y, s, c); poly(G_FOLD, 3, false, x, y, s, c);
        if (g == GL_DOCUMENTS) { poly(l1, 2, false, x, y, s, c); poly(l2, 2, false, x, y, s, c); }
        break; }
    case GL_DOWNLOADS: {
        static const P shaft[] = { {50,16}, {50,62} }, head[] = { {32,46}, {50,64}, {68,46} };
        static const P tray[] = { {20,82}, {80,82} };
        poly(shaft, 2, false, x, y, s, c); poly(head, 3, false, x, y, s, c); poly(tray, 2, false, x, y, s, c);
        break; }
    case GL_PICTURES: {
        static const P fr[] = { {14,22}, {86,22}, {86,78}, {14,78} };
        static const P mt[] = { {20,72}, {40,50}, {54,64}, {64,55}, {80,72} };
        poly(fr, 4, true, x, y, s, c); poly(mt, 5, false, x, y, s, c);
        ring(x, y, s, 66, 38, 6, 6, c);
        break; }
    case GL_PERSON: {
        static const P sh[] = { {20,84}, {26,68}, {38,60}, {62,60}, {74,68}, {80,84} };
        ring(x, y, s, 50, 34, 14, 14, c); poly(sh, 6, false, x, y, s, c);
        break; }
    case GL_CODE: {
        static const P l[] = { {36,28}, {16,50}, {36,72} }, r[] = { {64,28}, {84,50}, {64,72} };
        static const P sl[] = { {56,22}, {44,78} };
        poly(l, 3, false, x, y, s, c); poly(r, 3, false, x, y, s, c); poly(sl, 2, false, x, y, s, c);
        break; }
    case GL_WINDOWS: {
        static const P fr[] = { {14,22}, {86,22}, {86,78}, {14,78} }, bar[] = { {14,38}, {86,38} };
        poly(fr, 4, true, x, y, s, c); poly(bar, 2, false, x, y, s, c);
        break; }
    case GL_FOLDER:
        poly(G_FOLDER, 6, true, x, y, s, c);
        break;
    case GL_PLUS: {
        static const P v[] = { {50,20}, {50,80} }, h[] = { {20,50}, {80,50} };
        poly(v, 2, false, x, y, s, c); poly(h, 2, false, x, y, s, c);
        break; }
    case GL_SEARCH: {
        static const P hd[] = { {62,62}, {84,84} };
        ring(x, y, s, 44, 44, 26, 26, c); poly(hd, 2, false, x, y, s, c);
        break; }
    case GL_NETWORK: case GL_NETWORK_OFF: {
        static const P eq[] = { {16,50}, {84,50} };
        ring(x, y, s, 50, 50, 34, 34, c); ring(x, y, s, 50, 50, 15, 34, c);
        poly(eq, 2, false, x, y, s, c);
        if (g == GL_NETWORK_OFF) {
            static const P sl[] = { {14,86}, {86,14} };
            poly(sl, 2, false, x, y, s, c);
        }
        break; }
    case GL_CHEVRON: {
        static const P v[] = { {40,24}, {64,50}, {40,76} };
        poly(v, 3, false, x, y, s, c);
        break; }
    case GL_BACK: {
        static const P sh[] = { {80,50}, {22,50} }, hd[] = { {44,28}, {22,50}, {44,72} };
        poly(sh, 2, false, x, y, s, c); poly(hd, 3, false, x, y, s, c);
        break; }
    case GL_UP: {
        static const P sh[] = { {50,80}, {50,22} }, hd[] = { {28,44}, {50,22}, {72,44} };
        poly(sh, 2, false, x, y, s, c); poly(hd, 3, false, x, y, s, c);
        break; }
    case GL_GEAR: {
        static const signed char t[8][4] = { {50,10,50,22}, {78,22,70,30}, {90,50,78,50}, {78,78,70,70},
                                             {50,90,50,78}, {22,78,30,70}, {10,50,22,50}, {22,22,30,30} };
        ring(x, y, s, 50, 50, 28, 28, c); ring(x, y, s, 50, 50, 10, 10, c);
        for (int i = 0; i < 8; i++) {
            P l[2] = { { t[i][0], t[i][1] }, { t[i][2], t[i][3] } };
            poly(l, 2, false, x, y, s, c);
        }
        break; }
    case GL_POWER: {                            /* a ring open at the top, and a stroke */
        static const signed char cs[24] = { 100, 97, 87, 71, 50, 26, 0, -26, -50, -71, -87, -97,
                                            -100, -97, -87, -71, -50, -26, 0, 26, 50, 71, 87, 97 };
        for (int i = 20; i < 24 + 16; i++) {    /* from 300 to 240 degrees, the long way */
            int a = i % 24, b2 = (i + 1) % 24;
            GdiPoint p0 = { x * 16 + s * 16 * (5000 + 34 * cs[a]) / 10000, y * 16 + s * 16 * (5400 + 34 * cs[(a + 18) % 24]) / 10000 };
            GdiPoint p1 = { x * 16 + s * 16 * (5000 + 34 * cs[b2]) / 10000, y * 16 + s * 16 * (5400 + 34 * cs[(b2 + 18) % 24]) / 10000 };
            GdiLine(p0, p1, stroke_w(s), c);
        }
        static const P st[] = { {50,10}, {50,48} };
        poly(st, 2, false, x, y, s, c);
        break; }
    case GL_SPEAKER: {                          /* a speaker and two sound waves */
        static const P body[] = { {12,38}, {28,38}, {48,20}, {48,80}, {28,62}, {12,62} };
        static const P w1[] = { {60,38}, {66,50}, {60,62} }, w2[] = { {70,26}, {80,50}, {70,74} };
        poly(body, 6, true, x, y, s, c); poly(w1, 3, false, x, y, s, c); poly(w2, 3, false, x, y, s, c);
        break; }
    case GL_PRINTER: {                          /* a printer: its body, the paper in and out */
        static const P in[] = { {28,40}, {28,12}, {72,12}, {72,40} };
        static const P body[] = { {12,40}, {88,40}, {88,74}, {12,74} };
        static const P out[] = { {28,62}, {72,62}, {72,90}, {28,90} };
        poly(in, 4, false, x, y, s, c); poly(body, 4, true, x, y, s, c); poly(out, 4, true, x, y, s, c);
        break; }
    case GL_BLUETOOTH: {                        /* Bluetooth's rune */
        static const P rune[] = { {28,30}, {72,70}, {50,90}, {50,10}, {72,30}, {28,70} };
        poly(rune, 6, false, x, y, s, c);
        break; }
    case GL_SHIELD: {                           /* the firewall: a shield */
        static const P sh[] = { {50,6}, {88,20}, {84,58}, {50,94}, {16,58}, {12,20} };
        poly(sh, 6, true, x, y, s, c);
        break; }
    case GL_NOVA: {                             /* NovaOS: a four-pointed star */
        GdiPoint st[8] = { pt(x, y, s, 50, 4), pt(x, y, s, 60, 40), pt(x, y, s, 96, 50), pt(x, y, s, 60, 60),
                           pt(x, y, s, 50, 96), pt(x, y, s, 40, 60), pt(x, y, s, 4, 50), pt(x, y, s, 40, 40) };
        GdiFillPolygon(st, 8, c);
        break; }
    }
}

void AppDrawIcon(AppId id, int x, int y, int s)
{
    if (IconDraw(IconSetApp(id), x, y, s)) return;     /* the chosen icon set's (iconset.c) */
    GdiColor w = GDI_WHITE;
    switch (id) {
    case APP_TERMINAL: {
        static const P chev[] = { {28,34}, {44,50}, {28,66} }, cur[] = { {52,68}, {72,68} };
        tile(x, y, s, GDI_C(0x4A, 0x50, 0x5E), GDI_C(0x1E, 0x21, 0x28));
        poly(chev, 3, false, x, y, s, w);
        poly(cur, 2, false, x, y, s, GDI_C(0x5C, 0xC8, 0xFF));
        break; }
    case APP_EXPLORER:
        tile(x, y, s, GDI_C(0xFF, 0xCF, 0x4D), GDI_C(0xF0, 0x98, 0x1C));
        poly(G_FOLDER, 6, true, x, y, s, w);
        break;
    case APP_NOTEPAD: {
        static const P l1[] = { {40,52}, {60,52} }, l2[] = { {40,66}, {60,66} };
        tile(x, y, s, GDI_C(0x62, 0xA4, 0xFF), GDI_C(0x2A, 0x64, 0xE0));
        poly(G_PAGE, 5, true, x, y, s, w); poly(G_FOLD, 3, false, x, y, s, w);
        poly(l1, 2, false, x, y, s, w); poly(l2, 2, false, x, y, s, w);
        break; }
    case APP_SETTINGS: {
        GdiColor top = GDI_C(0x8A, 0x93, 0xA4), bot = GDI_C(0x4A, 0x52, 0x62);
        tile(x, y, s, top, bot);
        int cx = x + s / 2, cy = y + s / 2;
        static const signed char dir[8][2] = { {0,-30},{21,-21},{30,0},{21,21},{0,30},{-21,21},{-30,0},{-21,-21} };
        for (int i = 0; i < 8; i++)
            GdiLine(pt(cx, cy, s, 0, 0), pt(cx, cy, s, dir[i][0], dir[i][1]), s * 16 * 14 / 100, w);
        GdiFillCircle(cx, cy, s * 24 / 100, w);
        GdiFillCircle(cx, cy, s * 10 / 100, GdiLerp(top, bot, 128));
        break; }
    case APP_CALENDAR: {
        static const P body[] = { {20,26}, {80,26}, {80,80}, {20,80} }, hdr[] = { {20,42}, {80,42} };
        static const P r1[] = { {36,18}, {36,32} }, r2[] = { {64,18}, {64,32} };
        tile(x, y, s, GDI_C(0xFF, 0x7A, 0x6E), GDI_C(0xE0, 0x3C, 0x3C));
        poly(body, 4, true, x, y, s, w); poly(hdr, 2, false, x, y, s, w);
        poly(r1, 2, false, x, y, s, w); poly(r2, 2, false, x, y, s, w);
        if (s >= 36) GdiTextCenter(x, y + s * 61 / 100 - GDI_FONT_H / 2, s, "31", w);
        else {
            for (int i = 0; i < 3; i++)
                GdiFillCircle(x + s * (34 + 16 * i) / 100, y + s * 62 / 100, s > 20 ? 2 : 1, w);
        }
        break; }
    case APP_FIREFOX:
    case APP_NETSURF: {
        static const P eq[] = { {18,50}, {82,50} };
        tile(x, y, s, GDI_C(0x5E, 0x8E, 0xFF), GDI_C(0x2A, 0x4C, 0xD6));
        ring(x, y, s, 50, 50, 32, 32, w); ring(x, y, s, 50, 50, 14, 32, w);
        poly(eq, 2, false, x, y, s, w);
        break; }
    case APP_PHOTOS: {
        static const P mt[] = { {18,74}, {40,48}, {56,64}, {66,55}, {82,74} };
        static const P base[] = { {18,74}, {82,74} };
        tile(x, y, s, GDI_C(0x4F, 0xDB, 0xC8), GDI_C(0x16, 0x94, 0xA8));
        poly(mt, 5, false, x, y, s, w); poly(base, 2, false, x, y, s, w);
        GdiFillCircle(x + s * 66 / 100, y + s * 32 / 100, s * 8 / 100 + 1, w);
        break; }
    case APP_MEDIAPLAYER: {
        /* a play triangle on a violet tile */
        static const P tri[] = { {38,30}, {38,70}, {72,50} };
        tile(x, y, s, GDI_C(0xB0, 0x6A, 0xE8), GDI_C(0x7A, 0x2A, 0xC8));
        poly(tri, 3, true, x, y, s, w);
        break; }
    case APP_SETUP: {
        /* a disc over a drive: installing */
        tile(x, y, s, GDI_C(0x5A, 0xA8, 0xF0), GDI_C(0x1C, 0x5E, 0xB8));
        static const P drive[] = { {20,60}, {80,60}, {80,82}, {20,82} };
        poly(drive, 4, true, x, y, s, w);
        GdiFillCircle(x + s * 70 / 100, y + s * 71 / 100, s * 4 / 100 + 1, w);
        static const P arrow[] = { {50,16}, {50,48} }, head[] = { {38,36}, {50,48}, {62,36} };
        poly(arrow, 2, false, x, y, s, w);
        poly(head, 3, false, x, y, s, w);
        break; }
    case APP_WELCOME: {
        /* a person: setting up who uses this PC */
        static const P shoulders[] = { {24,82}, {28,66}, {40,58}, {60,58}, {72,66}, {76,82} };
        tile(x, y, s, GDI_C(0x5C, 0xD6, 0xA8), GDI_C(0x1E, 0x8A, 0x6A));
        ring(x, y, s, 50, 34, 13, 13, w);
        poly(shoulders, 6, false, x, y, s, w);
        break; }
    case APP_TASKMGR: {
        /* a performance graph in a window */
        static const P frame[] = { {18,24}, {82,24}, {82,76}, {18,76} };
        static const P line[] = { {24,62}, {36,62}, {44,40}, {54,58}, {62,34}, {70,52}, {76,52} };
        tile(x, y, s, GDI_C(0x4E, 0xD0, 0x8E), GDI_C(0x16, 0x84, 0x52));
        poly(frame, 4, true, x, y, s, w);
        poly(line, 7, false, x, y, s, w);
        break; }
    case APP_STORE: {
        /* a shopping bag */
        static const P bag[] = { {24,40}, {76,40}, {80,82}, {20,82} };
        static const P handle[] = { {38,40}, {38,32}, {44,22}, {56,22}, {62,32}, {62,40} };
        tile(x, y, s, GDI_C(0x4A, 0xA8, 0xFF), GDI_C(0x18, 0x6A, 0xD8));
        poly(handle, 6, false, x, y, s, w);
        poly(bag, 4, true, x, y, s, w);
        break; }
    default:
        letter_tile(AppGetInfo(id), x, y, s);
        break;
    }
}

/* Flat folder: a darker back with its tab, a lighter front */
void AppDrawFolderKindIcon(FolderKind k, int x, int y, int s)
{
    if (IconDraw(IconSetFolder(k), x, y, s)) return;
    int r = s * 8 / 100 + 1;
    GdiRoundRect(RECT(x + s * 6 / 100, y + s * 16 / 100, s * 40 / 100, s * 24 / 100), r,
                 GDI_C(0xE3, 0x9E, 0x21), GDI_TRANSPARENT);
    GdiRoundRect(RECT(x + s * 6 / 100, y + s * 24 / 100, s * 88 / 100, s * 60 / 100), r,
                 GDI_C(0xE3, 0x9E, 0x21), GDI_TRANSPARENT);
    GdiRoundGradV(RECT(x + s * 6 / 100, y + s * 32 / 100, s * 88 / 100, s * 52 / 100), r,
                  GDI_C(0xFF, 0xD6, 0x62), GDI_C(0xF7, 0xB9, 0x3A));
    if (k == FOLDER_PLAIN || s < 28) return;
    /* the folder's purpose, as a glyph on its front */
    static const Glyph gl[] = { GL_FOLDER, GL_DOCUMENTS, GL_DOWNLOADS, GL_PICTURES, GL_CODE };
    int e = s * 36 / 100;
    AppDrawGlyph(gl[k], x + (s - e) / 2, y + s * 40 / 100, e, GDI_C(0xB0, 0x6E, 0x0C));
}

void AppDrawFolderIcon(int x, int y, int s) { AppDrawFolderKindIcon(FOLDER_PLAIN, x, y, s); }

/* Flat document: a white page with a folded corner */
void AppDrawFileIcon(int x, int y, int s)
{
    if (IconDraw(IconSetFile(), x, y, s)) return;
    GdiPoint page[5] = { pt(x, y, s, 20, 6), pt(x, y, s, 60, 6), pt(x, y, s, 80, 26),
                         pt(x, y, s, 80, 94), pt(x, y, s, 20, 94) };
    GdiFillPolygon(page, 5, GDI_C(0xC4, 0xCA, 0xD4));
    int in = s >= 24 ? 16 * 1 : 8;               /* 1 px (1/2 px when tiny) border */
    GdiPoint inner[5] = { { page[0].x + in, page[0].y + in }, { page[1].x - in / 2, page[1].y + in },
                          { page[2].x - in, page[2].y + in / 2 }, { page[3].x - in, page[3].y - in },
                          { page[4].x + in, page[4].y - in } };
    GdiFillPolygon(inner, 5, GDI_C(0xFA, 0xFB, 0xFD));
    GdiPoint fold[3] = { pt(x, y, s, 60, 6), pt(x, y, s, 60, 26), pt(x, y, s, 80, 26) };
    GdiFillPolygon(fold, 3, GDI_C(0xDD, 0xE2, 0xEA));
    if (s >= 20)
        for (int i = 0; i < 3; i++)
            GdiLine(pt(x, y, s, 32, 46 + i * 14), pt(x, y, s, i == 2 ? 56 : 68, 46 + i * 14),
                    s * 16 * 5 / 100 < 16 ? 16 : s * 16 * 5 / 100, GDI_C(0x9A, 0xA6, 0xB8));
}

/* Flat monitor: "This PC" */
void AppDrawPcIcon(int x, int y, int s)
{
    if (IconDraw(IconSetPc(), x, y, s)) return;
    int r = s * 8 / 100 + 1;
    GdiRoundRect(RECT(x + s * 6 / 100, y + s * 12 / 100, s * 88 / 100, s * 60 / 100), r,
                 GDI_C(0x2A, 0x30, 0x3C), GDI_TRANSPARENT);
    GdiRoundGradV(RECT(x + s * 10 / 100, y + s * 16 / 100, s * 80 / 100, s * 52 / 100), r > 1 ? r - 1 : 1,
                  GDI_C(0x6C, 0xB6, 0xFF), GDI_C(0x2F, 0x6B, 0xE8));
    GdiFillRect(RECT(x + s * 44 / 100, y + s * 72 / 100, s * 12 / 100, s * 10 / 100), GDI_C(0x8A, 0x94, 0xA6));
    GdiRoundRect(RECT(x + s * 28 / 100, y + s * 80 / 100, s * 44 / 100, s * 7 / 100 + 1), s * 3 / 100 + 1,
                 GDI_C(0xB4, 0xBC, 0xC8), GDI_TRANSPARENT);
}

FolderKind AppFolderKind(const RamNode *d)
{
    if (!d || !d->dir || !d->parent || d->parent != RamfsRoot()) return FOLDER_PLAIN;
    static const struct { const char *name; FolderKind k; } known[] = {
        { "Documents", FOLDER_DOCUMENTS }, { "Downloads", FOLDER_DOWNLOADS },
        { "Pictures", FOLDER_PICTURES }, { "Projects", FOLDER_PROJECTS },
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (name_is(d->name, known[i].name)) return known[i].k;
    return FOLDER_PLAIN;
}

/* A window with a coloured title strip and the program's initial */
void AppDrawProgramIcon(const char *name, int x, int y, int s)
{
    FsLock();                                   /* (finds the program's file; the desktop draws without it) */
    bool drawn = IconDraw(AppProgramIcon(name), x, y, s);
    FsUnlock();
    if (drawn) return;
    /* A program without an icon: a tile in a colour picked from its name,
     * with its initial (or, when tiny, a window glyph) */
    static const GdiColor tint[] = {
        GDI_C(0x3A, 0x7B, 0xD5), GDI_C(0x2E, 0xA0, 0x6A), GDI_C(0xC8, 0x5A, 0x3A),
        GDI_C(0x8A, 0x4A, 0xC8), GDI_C(0x1E, 0x9A, 0xA8), GDI_C(0xB8, 0x8A, 0x1E),
    };
    unsigned h = 0;
    const char *nm = name && strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name;
    for (const char *p = nm; p && *p && *p != '.'; p++) h = h * 31 + (unsigned char)(*p | 0x20);
    GdiColor c = tint[h % (sizeof(tint) / sizeof(tint[0]))];
    tile(x, y, s, lighten(c, 50), c);
    if (s >= 24) {
        const char *base = name && strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name;
        char initial[2] = { base && base[0] ? (char)(base[0] & ~0x20) : '?', 0 };
        GdiTextBold(x + (s - GdiTextBoldW(initial)) / 2, y + (s - GDI_FONT_H) / 2, initial, GDI_WHITE);
    } else {
        AppDrawGlyph(GL_WINDOWS, x + s / 6, y + s / 6, s - s / 3, GDI_WHITE);
    }
}

/* -----------------------------------------------------------------------
 * "Not available yet" dialog for placeholder apps
 * ----------------------------------------------------------------------- */
#define PH_W 440
#define PH_H 170

static GdiRect ph_ok(const WND *w)
{
    GdiRect c = WmClientRect(w);
    return RECT(c.x + c.w - 112, c.y + c.h - 48, 96, 32);
}

static void ph_paint(WND *w)
{
    GdiRect c = WmClientRect(w);
    AppId id = (AppId)w->app;
    AppDrawIcon(id, c.x + 24, c.y + 24, 48);
    GdiTextBold(c.x + 92, c.y + 26, AppGetInfo(id)->name, UI_TEXT);
    GdiTextT(c.x + 92, c.y + 48, "isn't available on Kandaka yet.", UI_TEXT2);
    GdiTextT(c.x + 92, c.y + 70, "Kandaka runs Windows programs from C:\\Programs,", UI_TEXT3);
    GdiTextT(c.x + 92, c.y + 88, "but this one isn't installed.", UI_TEXT3);
    UiButton(ph_ok(w), "OK", true);
}

static void ph_mouse(WND *w, WmMouseMsg msg, int x, int y)
{
    GdiRect c = WmClientRect(w);
    if (msg == WM_MOUSE_UP && UiHit(ph_ok(w), x + c.x, y + c.y))
        WmDestroyWindow(w);
}

static void ph_key(WND *w, const KeyEvent *k)
{
    if (k->scancode == KEY_ENTER || k->scancode == KEY_ESC)
        WmDestroyWindow(w);
}

void PlaceholderOpen(AppId id)
{
    WND *w = AppCreateWindow(id, AppGetInfo(id)->name, PH_W, PH_H, UI_BG);
    if (!w) return;
    w->on_paint = ph_paint;
    w->on_mouse = ph_mouse;
    w->on_key   = ph_key;
}
