/*
 * ramfs.c — in-memory filesystem backing drive C: (see ramfs.h)
 */

#include "ramfs.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ke/printf.h"
#include "../ke/smp.h"
#include "../ke/spinlock.h"
#include "../ke/scheduler.h"

static RamNode g_root;

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int name_cmp(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return (unsigned char)lower(*a) - (unsigned char)lower(*b);
}

static bool is_sep(char c) { return c == '\\' || c == '/'; }

RamNode *RamfsRoot(void) { return &g_root; }

/* -----------------------------------------------------------------------
 * Mounted drives (see ramfs.h)
 * ----------------------------------------------------------------------- */
typedef struct {
    RamNode           *root;
    const RamfsSource *src;
    void              *vol;
    char               label[64];
    char               fs[8];
    UINT64             total;
} Drive;

static Drive g_drives[26];

static RamNode *top_of(const RamNode *n)
{
    while (n && n->parent) n = n->parent;
    return (RamNode *)n;
}

static Drive *drive_of(const RamNode *n)
{
    const RamNode *t = top_of(n);
    if (!t || !(t->xflags & RAMFS_X_EXTERN) || t->drive < 'A' || t->drive > 'Z') return NULL;
    return &g_drives[t->drive - 'A'];
}

RamNode *RamfsDriveRoot(char letter)
{
    letter = (char)(letter & ~0x20);
    if (letter == 'C') return &g_root;
    return letter >= 'A' && letter <= 'Z' ? g_drives[letter - 'A'].root : NULL;
}

UINT32 RamfsDriveMask(void)
{
    UINT32 m = 1u << 2;
    for (int i = 0; i < 26; i++) if (g_drives[i].root) m |= 1u << i;
    return m;
}

char RamfsDriveLetter(const RamNode *n)
{
    const RamNode *t = top_of(n);
    return t && t->drive ? t->drive : 'C';
}

static bool ext(const RamNode *n) { return n && (n->xflags & RAMFS_X_EXTERN); }

/* -----------------------------------------------------------------------
 * Hard links: a file's names form a ring of nodes sharing its contents
 * (@link is NULL on a file with one name)
 * ----------------------------------------------------------------------- */
#define SHARED_X (RAMFS_X_LOADED | RAMFS_X_DIRTY | RAMFS_X_NOWRITE | RAMFS_X_CHECKED | RAMFS_X_SDREAD | RAMFS_X_STAMPED)

RamNode *RamfsNextLink(RamNode *n) { return n->link ? n->link : n; }

int RamfsLinks(const RamNode *n)
{
    int k = 1;
    for (const RamNode *m = n->link; m && m != n; m = m->link) k++;
    return k;
}

const RamNode *RamfsFileId(const RamNode *n)
{
    const RamNode *id = n;
    for (const RamNode *m = n->link; m && m != n; m = m->link) if (m < id) id = m;
    return id;
}

static void mark(RamNode *n, UINT8 flags);
static void release_data(RamNode *f, char *old);

/* After @n's contents or details changed: its other names show the same */
static void sync_links(RamNode *n)
{
    for (RamNode *m = n->link; m && m != n; m = m->link) {
        m->data = n->data; m->size = n->size; m->cap = n->cap;
        m->attrs = n->attrs; m->ctime = n->ctime; m->mtime = n->mtime;
        m->sd = n->sd; m->sdlen = n->sdlen;
        m->lent = n->lent;
        m->xflags = (UINT8)((m->xflags & ~SHARED_X) | (n->xflags & SHARED_X));
        if (!ext(n) && (n->pflags & RAMFS_F_DIRTY)) mark(m, RAMFS_F_DIRTY);   /* (saved under each name) */
    }
}

/* Holders and pinners of the file, by any of its names */
static int ring_refs(const RamNode *n)
{
    int k = n->refs + n->pins;
    for (const RamNode *m = n->link; m && m != n; m = m->link) k += m->refs + m->pins;
    return k;
}
static int ring_pins(const RamNode *n)
{
    int k = n->pins;
    for (const RamNode *m = n->link; m && m != n; m = m->link) k += m->pins;
    return k;
}

/* @n leaves its ring (the other names keep the file) */
static void leave_ring(RamNode *n)
{
    if (!n->link) return;
    RamNode *p = n;
    while (p->link != n) p = p->link;
    p->link = n->link == p ? NULL : n->link;
    n->link = NULL;
}

/* @a and @b are one file: one ring */
static void join_rings(RamNode *a, RamNode *b)
{
    for (RamNode *m = a->link; m && m != a; m = m->link) if (m == b) return;
    RamNode *an = a->link ? a->link : a, *bn = b->link ? b->link : b;
    a->link = bn;
    b->link = an;
}

/* Another node of file @xref on the same drive, below @dir (only what is listed) */
static RamNode *find_xref(RamNode *dir, UINT64 xref, const RamNode *not)
{
    for (RamNode *c = dir->child; c; c = c->next) {
        if (c->dir) {
            RamNode *f = (c->xflags & RAMFS_X_LISTED) ? find_xref(c, xref, not) : NULL;
            if (f) return f;
        } else if (c != not && c->xref == xref) return c;
    }
    return NULL;
}

bool RamfsReadOnly(const RamNode *n)
{
    if (!ext(n)) return false;
    if (n->xflags & RAMFS_X_NOWRITE) return true;
    Drive *d = drive_of(n);
    if (!d || !d->src || !d->src->write) return true;
    if (!n->dir && !(n->xflags & RAMFS_X_CHECKED) && d->src->can_write) {   /* asked once per file */
        RamNode *m = (RamNode *)n;
        m->xflags |= RAMFS_X_CHECKED;
        bkl_acquire();                                  /* (the volume and disk drivers rely on it) */
        bool w = d->src->can_write(d->vol, n->xref);
        bkl_release();
        if (!w) { m->xflags |= RAMFS_X_NOWRITE; m->attrs |= 0x1u; }
        for (RamNode *o = m->link; o && o != m; o = o->link) {      /* (the answer is the file's: every name) */
            o->xflags |= m->xflags & (RAMFS_X_CHECKED | RAMFS_X_NOWRITE);
            o->attrs |= m->attrs & 0x1u;
        }
        if (!w) return true;
    }
    return false;
}

bool RamfsDriveInfo(const RamNode *n, const char **label, const char **fs, UINT64 *total)
{
    Drive *d = drive_of(n);
    if (!d) return false;
    if (label) *label = d->label;
    if (fs) *fs = d->fs;
    if (total) *total = d->total;
    return true;
}

/* Drive C:'s files: their number, their contents, those in memory and
 * the memory those take (a file with several names counted once) */
static void usage(const RamNode *d, UINT64 *files, UINT64 *bytes, UINT64 *inmem, UINT64 *held)
{
    for (const RamNode *c = d->child; c; c = c->next) {
        if (c->dir) { if (!ext(c)) usage(c, files, bytes, inmem, held); continue; }
        if (c->link && RamfsFileId(c) != c) continue;
        (*files)++;
        *bytes += c->size;
        if (!c->out) *inmem += c->size;
        *held += c->data ? ksize(c->data) : 0;
    }
}

void RamfsUsage(UINT64 *files, UINT64 *bytes, UINT64 *inmem, UINT64 *held)
{
    *files = *bytes = *inmem = *held = 0;
    usage(&g_root, files, bytes, inmem, held);
}

UINT64 RamfsDriveFree(const RamNode *n)
{
    Drive *d = drive_of(n);
    if (!d || !d->src || !d->src->write || !d->src->free_bytes) return 0;
    bkl_acquire();
    UINT64 free = d->src->free_bytes(d->vol);
    bkl_release();
    return free;
}

RamNode *RamfsMountDrive(char letter, const RamfsSource *src, void *vol, UINT64 root_ref, const char *label,
                         const char *fs, UINT64 total_bytes)
{
    letter = (char)(letter & ~0x20);
    if (letter < 'D' || letter > 'Z' || g_drives[letter - 'A'].root) return NULL;
    RamNode *r = kzalloc(sizeof(RamNode));
    if (!r) return NULL;
    r->dir = true;
    r->drive = letter;
    r->xflags = RAMFS_X_EXTERN;
    r->xref = root_ref;
    Drive *d = &g_drives[letter - 'A'];
    d->src = src;
    d->vol = vol;
    memset(d->label, 0, sizeof(d->label));
    strncpy(d->label, label ? label : "", sizeof(d->label) - 1);
    memset(d->fs, 0, sizeof(d->fs));
    strncpy(d->fs, fs ? fs : "", sizeof(d->fs) - 1);
    d->total = total_bytes;
    d->root = r;
    return r;
}

static UINT32 g_xdirty, g_xchanges;

static void forget_dirty(RamNode *n)
{
    for (RamNode *c = n->child; c; c = c->next) {
        if (c->dir) forget_dirty(c);
        else if (c->xflags & RAMFS_X_DIRTY) { c->xflags &= (UINT8)~RAMFS_X_DIRTY; __atomic_sub_fetch(&g_xdirty, 1, __ATOMIC_RELAXED); }
    }
}

/* @n and what is below it, gone from memory (nothing holds them) */
static void free_tree(RamNode *n)
{
    for (RamNode *c = n->child, *next; c; c = next) {
        next = c->next;
        free_tree(c);
    }
    if (n->link) leave_ring(n);
    else { release_data(n, n->data); kfree(n->sd); }
    kfree(n);
}

static bool held(const RamNode *n)
{
    if (n->refs > 0 || n->pins > 0) return true;
    for (const RamNode *c = n->child; c; c = c->next) if (held(c)) return true;
    return false;
}

bool RamfsMountC(const RamfsSource *src, void *vol, UINT64 root_ref, const char *label, const char *fs,
                 UINT64 total_bytes)
{
    Drive *d = &g_drives['C' - 'A'];
    if (d->root || held(&g_root)) return false;
    for (RamNode *c = g_root.child, *next; c; c = next) {     /* (the starter files: on the disk already) */
        next = c->next;
        free_tree(c);
    }
    g_root.child = NULL;
    kfree(g_root.sd);
    g_root.sd = NULL;
    g_root.sdlen = 0;
    g_root.pflags = 0;
    g_root.xflags = RAMFS_X_EXTERN;
    g_root.xref = root_ref;
    d->src = src;
    d->vol = vol;
    memset(d->label, 0, sizeof(d->label));
    strncpy(d->label, label ? label : "", sizeof(d->label) - 1);
    memset(d->fs, 0, sizeof(d->fs));
    strncpy(d->fs, fs ? fs : "", sizeof(d->fs) - 1);
    d->total = total_bytes;
    d->root = &g_root;
    return true;
}

bool RamfsCOnDisk(void) { return g_drives['C' - 'A'].root != NULL; }

void *RamfsUnmountDrive(char letter)
{
    letter = (char)(letter & ~0x20);
    if (letter < 'D' || letter > 'Z') return NULL;
    Drive *d = &g_drives[letter - 'A'];
    if (!d->root) return NULL;
    void *vol = d->vol;
    /* The old tree is cut loose: its root no longer names a drive, so
     * nothing below it reads from the volume again (RamfsLoad fails).
     * Its nodes stay allocated for whoever still holds one. */
    d->root->drive = '?';
    forget_dirty(d->root);                          /* (what was not written is lost with the disk) */
    memset(d, 0, sizeof(*d));
    return vol;
}

bool RamfsDetached(const RamNode *n)
{
    const RamNode *t = top_of(n);
    return t && (t->xflags & RAMFS_X_EXTERN) && t->drive == '?';
}

/* -----------------------------------------------------------------------
 * Change tracking (see ramfs.h)
 * ----------------------------------------------------------------------- */
static RamfsMode g_mode = RAMFS_SEEDING;
static UINT64 (*g_clock)(void);
void RamfsSetClock(UINT64 (*now)(void)) { g_clock = now; }
UINT64 RamfsNow(void) { return g_clock ? g_clock() : 0; }
static void touch(RamNode *n) { if (g_clock) n->mtime = g_clock(); }
static UINT32 g_changes;
static void (*g_removed_hook)(const char *path);

void RamfsSetMode(RamfsMode mode) { g_mode = mode; }
UINT32 RamfsChanges(void) { return g_changes; }
void RamfsSetRemovedHook(void (*fn)(const char *path)) { g_removed_hook = fn; }
static void (*g_change_hook)(RamNode *dir);
void RamfsSetChangeHook(void (*fn)(RamNode *dir)) { g_change_hook = fn; }

/* (Atomically: writers of different files share the lock, see FsLockShared) */
static void mark(RamNode *n, UINT8 flags)
{
    if (n && g_change_hook && g_mode != RAMFS_LOADING) g_change_hook((flags & RAMFS_F_DIRTYDIR) ? n : n->parent ? n->parent : n);
    RamfsMarkUnsaved(n, flags);
}

void RamfsMarkUnsaved(RamNode *n, UINT8 flags)
{
    if (g_mode != RAMFS_TRACK || !n || ext(n)) return;          /* (other drives are not saved with C:) */
    __atomic_or_fetch(&n->pflags, flags, __ATOMIC_RELAXED);
    for (RamNode *a = n->parent; a && !(a->pflags & RAMFS_F_SUB); a = a->parent)
        __atomic_or_fetch(&a->pflags, RAMFS_F_SUB, __ATOMIC_RELAXED);
    if (n->parent) __atomic_or_fetch(&n->parent->pflags, RAMFS_F_SUB, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_changes, 1, __ATOMIC_RELAXED);
}

/* Before @n moves or goes away: report its starter files, which then stop being ones. */
static void report_seeds(RamNode *n)
{
    if (g_mode != RAMFS_TRACK) return;
    if ((n->pflags & RAMFS_F_SEED) && g_removed_hook) {
        char path[RAMFS_PATH_MAX];
        RamfsPath(n, path, sizeof(path));
        g_removed_hook(path);
    }
    n->pflags &= (UINT8)~RAMFS_F_SEED;
    for (RamNode *c = n->child; c; c = c->next) report_seeds(c);
}

/* A moved subtree is new at its destination: save all of it. */
static void mark_moved(RamNode *n)
{
    n->pflags &= (UINT8)~RAMFS_F_SEALED;
    mark(n, n->dir ? (RAMFS_F_DIRTY | RAMFS_F_DIRTYDIR) : RAMFS_F_DIRTY);
    for (RamNode *c = n->child; c; c = c->next) mark_moved(c);
}

/* A mounted volume's file system that can write @n's details (NULL for drive C: and read-only volumes) */
static const RamfsSource *writer(const RamNode *n, Drive **dp)
{
    Drive *d = ext(n) ? drive_of(n) : NULL;
    if (!d || !d->src || !d->src->write || (n->xflags & RAMFS_X_NOWRITE)) return NULL;
    *dp = d;
    return d->src;
}

bool RamfsMarkChanged(RamNode *n)
{
    if (!n) return true;
    mark(n, RAMFS_F_DIRTY);
    bool ok = true;
    Drive *d;
    const RamfsSource *src = writer(n, &d);
    if (src && src->set_info) {                     /* on a mounted volume: on its disk at once */
        bkl_acquire();
        ok = src->set_info(d->vol, n->xref, n->ctime, n->mtime, n->attrs);
        bkl_release();
        if (!n->dir) n->xflags |= RAMFS_X_STAMPED;  /* (writing the contents later stamps them again) */
    }
    sync_links(n);
    return ok;
}

bool RamfsSecurityChanged(RamNode *n)
{
    if (!n) return true;
    mark(n, RAMFS_F_DIRTY);
    n->xflags |= RAMFS_X_SDREAD;                    /* (what the volume had is replaced) */
    sync_links(n);
    Drive *d;
    const RamfsSource *src = writer(n, &d);
    if (!src || !src->set_security) return true;    /* (FAT: in memory only) */
    bkl_acquire();
    bool ok = src->set_security(d->vol, n->xref, n->sd, n->sdlen);
    bkl_release();
    return ok;
}

bool RamfsKeepsSecurity(const RamNode *n)
{
    Drive *d;
    const RamfsSource *src = ext(n) ? writer(n, &d) : NULL;
    return n && (!ext(n) || (src && src->set_security));
}

/* (Readers share the lock here: the descriptor goes in with one atomic
 * exchange, and one that lost the race to another reader is dropped) */
void RamfsLoadSecurity(RamNode *n)
{
    if (!ext(n) || (__atomic_load_n(&n->xflags, __ATOMIC_ACQUIRE) & RAMFS_X_SDREAD)) return;
    Drive *d = drive_of(n);
    UINT8 *sd = NULL;
    UINT32 len = 0;
    if (d && d->src && d->src->security && (sd = kmalloc(4096))) {
        bkl_acquire();
        bool ok = d->src->security(d->vol, n->xref, sd, 4096, &len);
        bkl_release();
        if (!ok || !len || len > 4096) { kfree(sd); sd = NULL; }
    }
    RamNode *m = n;
    do {                                            /* (its other names share it) */
        UINT8 *none = NULL;
        if (sd) {
            __atomic_store_n(&m->sdlen, len, __ATOMIC_RELAXED);
            if (!__atomic_compare_exchange_n(&m->sd, &none, sd, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) && m == n) {
                kfree(sd);                          /* another reader put it in first */
                sd = NULL;
            }
        }
        __atomic_or_fetch(&m->xflags, RAMFS_X_SDREAD, __ATOMIC_RELEASE);
        m = m->link;
    } while (m && m != n);
}

/* Directories first, then case-insensitive by name */
static bool sorts_before(const RamNode *a, const RamNode *b)
{
    if (a->dir != b->dir) return a->dir;
    return name_cmp(a->name, b->name) < 0;
}

static RamNode *find_in(RamNode *dir, const char *name)
{
    for (RamNode *c = dir->child; c; c = c->next)
        if (!name_cmp(c->name, name)) return c;
    return NULL;
}

/* Reading a directory of a mounted volume: entries arrive about in order,
 * so each goes after the last one put in when it can (no list walk) */
typedef struct { RamNode *dir, *last_dir, *last_file; bool ro; } Fill;

static bool fill_add(const RamfsExtEntry *e, void *ctx)
{
    Fill *f = ctx;
    size_t len = strnlen(e->name, RAMFS_NAME_MAX);
    if (!len || len >= RAMFS_NAME_MAX || strchr(e->name, '\\') || strchr(e->name, '/')) return true;
    RamNode *n = kzalloc(sizeof(RamNode));
    if (!n) return false;
    memcpy(n->name, e->name, len + 1);
    n->dir = e->dir;
    n->parent = f->dir;
    n->xflags = RAMFS_X_EXTERN;
    n->xref = e->ref;
    n->size = e->dir ? 0 : e->size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (UINT32)e->size;
    n->ctime = e->ctime;
    n->mtime = e->mtime;
    if (!e->dir && (e->attrs & 0x4A00u)) n->xflags |= RAMFS_X_NOWRITE;   /* SPARSE_FILE, COMPRESSED, ENCRYPTED */
    n->attrs = (e->attrs & 0x27u) | (f->ro || (n->xflags & RAMFS_X_NOWRITE) ? 0x1u : 0);   /* FILE_ATTRIBUTE_READONLY */
    RamNode **last = e->dir ? &f->last_dir : &f->last_file;
    RamNode **pp;
    if (*last && sorts_before(*last, n)) pp = &(*last)->next;
    else if (!e->dir && f->last_dir && !*last) pp = &f->last_dir->next;
    else pp = &f->dir->child;
    while (*pp && sorts_before(*pp, n)) pp = &(*pp)->next;
    if (*pp && !name_cmp((*pp)->name, n->name)) { kfree(n); return true; }   /* another name for one entry */
    n->next = *pp;
    *pp = n;
    *last = n;
    return true;
}

/* A mounted volume's directory listing or file contents, read in under the
 * big kernel lock, which the volume and disk drivers rely on */
static bool load(RamNode *n, Drive *d)
{
    if (n->dir) {
        if (n->xflags & RAMFS_X_LISTED) return true;
        n->xflags |= RAMFS_X_LISTED;
        Fill f = { n, NULL, NULL, RamfsReadOnly(n) };
        if (d->src->list(d->vol, n->xref, fill_add, &f)) return true;
        kprintf("[RAMFS] %c: a directory could not be read\n", top_of(n)->drive);
        return false;                                            /* (what was read stays) */
    }
    if (n->xflags & RAMFS_X_LOADED) return true;
    if (!n->link && d->src->links && d->src->links(d->vol, n->xref) > 1) {   /* another of its names loaded? */
        RamNode *o = find_xref(top_of(n), n->xref, n);
        if (o) {
            join_rings(o, n);
            sync_links(o);
            if (n->xflags & RAMFS_X_LOADED) return true;
        }
    }
    UINT64 size;
    if (!d->src->size(d->vol, n->xref, &size) || size > RAMFS_FILE_MAX) return false;
    char *buf = kmalloc(size ? size : 1);
    if (!buf) return false;
    if (!d->src->read(d->vol, n->xref, 0, buf, size)) { kfree(buf); return false; }
    n->data = buf;
    n->size = n->cap = (UINT32)size;
    n->xflags |= RAMFS_X_LOADED;
    sync_links(n);
    return true;
}

/* ---------------------------------------------------------------------------
 * Drive C:'s saved contents let go of (see ramfs.h): read back from the
 * data disk by persist.c's reader.  Under the big kernel lock, as the
 * mounted volumes' loads: callers may share the file-system lock, and the
 * reader may sleep (it waits for a save), so @f is looked at again after.
 * ------------------------------------------------------------------------- */
static bool (*g_backing)(RamNode *f, char *buf);

void RamfsSetBacking(bool (*read)(RamNode *f, char *buf)) { g_backing = read; }
UINT32 RamfsSeconds(void) { return (UINT32)(sched_ticks() / 100); }

static bool load_saved(RamNode *f, bool (*read)(RamNode *f, char *buf))
{
    if (!f->out) return true;
    char *buf = kmalloc(f->size ? f->size : 1);
    if (!buf) return false;
    bool ok = read && read(f, buf);
    if (!f->out) { kfree(buf); return true; }                  /* (read in meanwhile) */
    if (!ok) {
        char path[RAMFS_PATH_MAX];
        RamfsPath(f, path, sizeof(path));
        kprintf("[RAMFS] %s could not be read back from the data disk\n", path);
        kfree(buf);
        return false;
    }
    f->data = buf;
    f->cap = f->size;
    f->out = 0;
    f->used = RamfsSeconds();
    return true;
}

bool RamfsLoadWith(RamNode *f, bool (*read)(RamNode *f, char *buf))
{
    if (!f || !f->out) return true;
    bkl_acquire();
    bool ok = load_saved(f, read);
    bkl_release();
    return ok;
}

bool RamfsLoaded(const RamNode *n)
{
    if (!n) return true;
    if (ext(n)) return (n->xflags & (n->dir ? RAMFS_X_LISTED : RAMFS_X_LOADED)) != 0;
    return !n->out;
}

bool RamfsCanLetGo(const RamNode *f)
{
    return f && !f->dir && !ext(f) && !f->out && f->data && !f->link && f->size >= RAMFS_OUT_MIN &&
           !(f->pflags & (RAMFS_F_SEALED | RAMFS_F_SEED | RAMFS_F_DIRTY)) && f->refs <= 0 && f->pins <= 0;
}

UINT64 RamfsLetGo(RamNode *f, UINT64 bref)
{
    if (!RamfsCanLetGo(f)) return 0;
    UINT64 took = ksize(f->data);
    release_data(f, f->data);                                  /* (a save that has them lent keeps them) */
    f->data = NULL;
    f->cap = 0;
    f->lent = 0;
    f->out = 1;
    f->bref = bref;
    return took;
}

void RamfsSetSaved(RamNode *f, UINT32 size, UINT64 bref)
{
    if (!f || f->dir || ext(f) || f->link || f->refs > 0) return;
    release_data(f, f->data);
    f->data = NULL;
    f->size = size;
    f->cap = 0;
    f->out = size ? 1 : 0;
    f->bref = bref;
    f->used = 0;                                                /* (never wanted yet) */
}

bool RamfsLoad(RamNode *n)
{
    Drive *d;
    if (!n) return true;
    if (!(n->xflags & RAMFS_X_EXTERN)) return !n->out || RamfsLoadWith(n, g_backing);
    if (!(d = drive_of(n)) || !d->src) return false;               /* (its drive was unmounted) */
    if (n->xflags & (n->dir ? RAMFS_X_LISTED : RAMFS_X_LOADED)) return true;
    bkl_acquire();
    bool ok = load(n, d);
    bkl_release();
    return ok;
}

static RamNode *resolve(RamNode *cwd, const char *path, bool *unloaded);

/* The paths of a file's names, as its volume lists them (RamfsGatherLinks) */
#define GATHER_MAX 16
typedef struct { char *paths[GATHER_MAX]; int n; } Gather;

static bool gather_add(const char *path, void *ctx)
{
    Gather *g = ctx;
    if (g->n >= GATHER_MAX) return false;
    size_t l = strlen(path);
    if (l >= RAMFS_PATH_MAX || !(g->paths[g->n] = kmalloc(l + 1))) return false;
    memcpy(g->paths[g->n++], path, l + 1);
    return true;
}

void RamfsGatherLinks(RamNode *n)
{
    Drive *d;
    if (!n || n->dir || !ext(n) || !(d = drive_of(n)) || !d->src || !d->src->names || !d->src->links) return;
    Gather g = { { NULL }, 0 };
    bkl_acquire();
    if (d->src->links(d->vol, n->xref) > (UINT32)RamfsLinks(n))
        d->src->names(d->vol, n->xref, gather_add, &g);
    for (int i = 0; i < g.n; i++) {                          /* (resolving lists the directories on the way) */
        RamNode *m = resolve(top_of(n), g.paths[i], NULL);
        if (m && m != n && !m->dir && m->xref == n->xref) {
            RamNode *had = (m->xflags & RAMFS_X_LOADED) ? m : n;  /* (one ring loads its contents once) */
            join_rings(n, m);
            sync_links(had);
        }
        kfree(g.paths[i]);
    }
    bkl_release();
}

static RamNode *find_id(RamNode *dir, UINT64 id)
{
    for (RamNode *c = dir->child; c; c = c->next) {
        if ((UINT64)(uintptr_t)(c->dir ? c : RamfsFileId(c)) == id) return c;
        RamNode *f = c->dir && RamfsLoaded(c) ? find_id(c, id) : NULL;
        if (f) return f;
    }
    return NULL;
}

RamNode *RamfsFindId(RamNode *any, UINT64 id)
{
    RamNode *top = top_of(any);
    if (!top || !id) return NULL;
    return (UINT64)(uintptr_t)top == id ? top : find_id(top, id);
}

/* Files on mounted volumes whose new contents are not on the disk yet */
UINT32 RamfsExtDirty(void)   { return g_xdirty; }
UINT32 RamfsExtChanges(void) { return g_xchanges; }

/* (Under the file's own lock, maybe with the file-system lock shared:
 * the counts are atomic, see FsLockShared) */
static void set_dirty(RamNode *f)
{
    if (!(f->xflags & RAMFS_X_DIRTY)) __atomic_add_fetch(&g_xdirty, 1, __ATOMIC_RELAXED);
    f->xflags |= RAMFS_X_LOADED | RAMFS_X_DIRTY;
    __atomic_add_fetch(&g_xchanges, 1, __ATOMIC_RELAXED);
    sync_links(f);
}

/* Write @f's contents to its volume (it is clean afterwards either way:
 * a file that can't be written is reported once, not tried forever) */
static bool flush_file(RamNode *f)
{
    if (!(f->xflags & RAMFS_X_DIRTY)) return true;
    f->xflags &= (UINT8)~RAMFS_X_DIRTY;
    sync_links(f);                                  /* (its other names: the one write covers them) */
    __atomic_sub_fetch(&g_xdirty, 1, __ATOMIC_RELAXED);
    Drive *d = drive_of(f);
    bkl_acquire();                                  /* (the volume and disk drivers rely on it) */
    bool ok = d && d->src && d->src->write && d->src->write(d->vol, f->xref, f->data, f->size);
    if (ok && (f->xflags & RAMFS_X_STAMPED) && d->src->set_info) {   /* times set: writing stamped the file anew */
        ok = d->src->set_info(d->vol, f->xref, f->ctime, f->mtime, f->attrs);
        f->xflags &= (UINT8)~RAMFS_X_STAMPED;
        sync_links(f);
    }
    bkl_release();
    if (!ok) {
        char path[RAMFS_PATH_MAX];
        RamfsPath(f, path, sizeof(path));
        kprintf("[RAMFS] %s could not be written to its disk\n", path);
    }
    return ok;
}

/* The contents of a mounted volume's file go when nothing holds it */
static void unload(RamNode *f)
{
    if (!(f->xflags & RAMFS_X_LOADED) || ring_refs(f) > 0) return;
    flush_file(f);
    kfree(f->data);
    f->data = NULL;
    f->cap = 0;
    f->xflags &= (UINT8)~RAMFS_X_LOADED;
    sync_links(f);
}

static bool flush_tree(RamNode *n)
{
    bool ok = true;
    for (RamNode *c = n->child; c; c = c->next) {
        if (c->dir) { if (c->xflags & RAMFS_X_LISTED) ok &= flush_tree(c); }
        else if (c->xflags & RAMFS_X_DIRTY) { ok &= flush_file(c); unload(c); }
    }
    return ok;
}

bool RamfsFlush(void)
{
    bool ok = true;
    for (int i = 0; i < 26 && g_xdirty; i++)
        if (g_drives[i].root) ok &= flush_tree(g_drives[i].root);
    return ok;
}

RamNode *RamfsFind(RamNode *dir, const char *name)
{
    if (!dir || !dir->dir) return NULL;
    RamfsLoad(dir);
    return find_in(dir, name);
}

int RamfsCount(const RamNode *dir)
{
    int n = 0;
    if (dir && dir->dir) {
        RamfsLoad((RamNode *)dir);
        for (const RamNode *c = dir->child; c; c = c->next) n++;
    }
    return n;
}

RamNode *RamfsCreate(RamNode *dir, const char *name, bool is_dir)
{
    if (!dir || !dir->dir || !name || !*name) return NULL;
    if (RamfsReadOnly(dir)) {                                   /* only what is already there */
        RamNode *e = RamfsFind(dir, name);
        return e && e->dir == is_dir ? e : NULL;
    }
    size_t len = strlen(name);
    if (len >= RAMFS_NAME_MAX) return NULL;
    for (size_t i = 0; i < len; i++)
        if (is_sep(name[i]) || name[i] == ':') return NULL;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return NULL;

    RamNode *existing = RamfsFind(dir, name);
    if (existing) return existing->dir == is_dir ? existing : NULL;

    RamNode *n = kzalloc(sizeof(RamNode));
    if (!n) return NULL;
    memcpy(n->name, name, len + 1);
    n->dir    = is_dir;
    n->parent = dir;
    if (ext(dir)) {                                             /* on a mounted volume: on its disk first */
        Drive *d = drive_of(dir);
        bkl_acquire();
        bool ok = d->src->create(d->vol, dir->xref, name, is_dir, &n->xref);
        bkl_release();
        if (!ok) { kfree(n); return NULL; }
        n->xflags = RAMFS_X_EXTERN | RAMFS_X_SDREAD | (is_dir ? RAMFS_X_LISTED : RAMFS_X_LOADED);   /* (it inherits) */
    } else
        n->pflags = g_mode == RAMFS_SEEDING ? RAMFS_F_SEED : g_mode == RAMFS_INSTALLING ? RAMFS_F_SEALED : 0;
    touch(n);
    n->ctime = n->mtime;

    RamNode **pp = &dir->child;
    while (*pp && sorts_before(*pp, n)) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    mark(n, RAMFS_F_DIRTY);
    mark(dir, RAMFS_F_DIRTYDIR);
    return n;
}

/* ---------------------------------------------------------------------------
 * Contents lent to a save (RamfsLend): one save at a time lends; a lent
 * buffer is freed by RamfsGiveBackAll if the file let go of it meanwhile
 * ("orphan").  RamNode.lent says a node's buffer may be in the list.
 * ------------------------------------------------------------------------- */
typedef struct { const char *buf; bool orphan; } Lent;
static KSpinLock g_lent_lock = KSPINLOCK_INIT;
static Lent *g_lent;
static UINT32 g_nlent, g_lent_cap;

static int lent_find(const char *buf)          /* (g_lent_lock held) */
{
    for (UINT32 i = 0; i < g_nlent; i++) if (g_lent[i].buf == buf && !g_lent[i].orphan) return (int)i;
    return -1;
}

const char *RamfsLend(RamNode *f)
{
    if (!f || f->dir || !f->data) return NULL;   /* (an empty file has none) */
    if (g_nlent == g_lent_cap) {                /* (only the lender changes the list's size) */
        UINT32 cap = g_lent_cap ? 2 * g_lent_cap : 64;
        Lent *nl = kmalloc(sizeof(Lent) * cap);
        if (!nl) return NULL;
        IrqState s = spin_lock_irqsave(&g_lent_lock);
        if (g_nlent) memcpy(nl, g_lent, sizeof(Lent) * g_nlent);
        Lent *old = g_lent;
        g_lent = nl;
        g_lent_cap = cap;
        spin_unlock_irqrestore(&g_lent_lock, s);
        kfree(old);
    }
    IrqState s = spin_lock_irqsave(&g_lent_lock);
    if (!f->lent || lent_find(f->data) < 0) g_lent[g_nlent++] = (Lent){ f->data, false };
    spin_unlock_irqrestore(&g_lent_lock, s);
    f->lent = 1;
    for (RamNode *m = f->link; m && m != f; m = m->link) m->lent = 1;
    return f->data;
}

void RamfsGiveBackAll(void)
{
    IrqState s = spin_lock_irqsave(&g_lent_lock);
    Lent *list = g_lent;
    UINT32 n = g_nlent;
    g_lent = NULL;
    g_nlent = g_lent_cap = 0;
    spin_unlock_irqrestore(&g_lent_lock, s);
    for (UINT32 i = 0; i < n; i++) if (list[i].orphan) kfree((void *)list[i].buf);
    kfree(list);
}

/* @f lets go of its contents @old (replaced or deleted): freed now, or by
 * RamfsGiveBackAll if a save has them */
static void release_data(RamNode *f, char *old)
{
    if (f->lent && old) {
        IrqState s = spin_lock_irqsave(&g_lent_lock);
        int i = lent_find(old);
        if (i >= 0) g_lent[i].orphan = true;
        spin_unlock_irqrestore(&g_lent_lock, s);
        if (i >= 0) return;
    }
    kfree(old);
}

/* Before @f's contents change where they are: if a save has them, @f gets
 * a copy (its other names too, through sync_links).  False when out of memory. */
static bool unshare(RamNode *f)
{
    if (!f->lent) return true;
    IrqState s = spin_lock_irqsave(&g_lent_lock);
    bool lent = f->data && lent_find(f->data) >= 0;
    spin_unlock_irqrestore(&g_lent_lock, s);
    if (lent) {
        char *nb = kmalloc(f->cap ? f->cap : 1);  /* (the save keeps the old ones until it gives them back) */
        if (!nb) return false;
        if (f->size) memcpy(nb, f->data, f->size);
        release_data(f, f->data);
        f->data = nb;
    }
    f->lent = 0;
    for (RamNode *m = f->link; m && m != f; m = m->link) { m->lent = 0; m->data = f->data; }
    return true;
}

/* Whether @f, on a mounted volume, can grow to @len bytes there (a file on
 * drive C: is limited by memory alone) */
bool RamfsFits(RamNode *f, UINT64 len)
{
    if (!ext(f) || len <= f->size) return true;
    Drive *d = drive_of(f);
    if (!d || !d->src || !d->src->fits) return true;
    bkl_acquire();                                  /* (the volume and disk drivers rely on it) */
    bool ok = d->src->fits(d->vol, len);
    bkl_release();
    return ok;
}

bool RamfsWrite(RamNode *f, const char *data, UINT32 len)
{
    if (!f || f->dir || ring_pins(f) || len > RAMFS_FILE_MAX || RamfsReadOnly(f) || !RamfsFits(f, len)) return false;
    char *buf = NULL;
    if (len) {
        buf = kmalloc(len);
        if (!buf) return false;
        memcpy(buf, data, len);
    }
    release_data(f, f->data);
    f->data = buf;
    f->size = len;
    f->cap = len;
    f->out = 0;
    if (ext(f)) set_dirty(f);
    mark(f, RAMFS_F_DIRTY);
    touch(f);
    sync_links(f);
    return true;
}

bool RamfsWriteOwned(RamNode *f, char *buf, UINT32 len)
{
    if (!f || f->dir || ring_pins(f) || len > RAMFS_FILE_MAX || RamfsReadOnly(f) || !RamfsFits(f, len)) return false;
    release_data(f, f->data);
    f->data = buf;
    f->size = len;
    f->cap = len;
    f->out = 0;
    if (ext(f)) set_dirty(f);                       /* (on a mounted volume: written when let go of) */
    mark(f, RAMFS_F_DIRTY);
    touch(f);
    sync_links(f);
    return true;
}

/* Grow capacity to at least @need: where the contents are when the memory
 * after them is free, else into a new buffer, bigger than asked when @exact
 * is false (so appends are cheap): doubling while small, then by a quarter,
 * so a file of hundreds of MiB written in pieces doesn't hold twice its
 * size; trim() gives the rest back once the file is closed */
static bool reserve(RamNode *f, UINT32 need, bool exact)
{
    if (need <= f->cap) return true;
    if (need > RAMFS_FILE_MAX) return false;
    if (f->data && kresize(f->data, need)) {
        f->cap = (UINT32)ksize(f->data);
        return true;
    }
    UINT32 cap = f->cap ? f->cap : 256;
    while (cap < need) {
        UINT32 more = cap < (64u << 20) ? cap : cap / 4;
        cap = cap > RAMFS_FILE_MAX - more ? RAMFS_FILE_MAX : cap + more;
    }
    if (exact) cap = need;
    char *nb = kmalloc(cap);
    if (!nb) return false;
    if (f->size) memcpy(nb, f->data, f->size);
    release_data(f, f->data);
    f->data = nb;
    f->cap = cap;
    return true;
}

bool RamfsWriteAt(RamNode *f, UINT32 off, const void *data, UINT32 len)
{
    if (!f || f->dir || ring_pins(f) || off > RAMFS_FILE_MAX || len > RAMFS_FILE_MAX - off || RamfsReadOnly(f)) return false;
    if (!RamfsFits(f, (UINT64)off + len) || !RamfsLoad(f) || !unshare(f) || !reserve(f, off + len, false)) return false;
    if (ext(f)) set_dirty(f);
    if (off > f->size) memset(f->data + f->size, 0, off - f->size);
    memcpy(f->data + off, data, len);
    if (off + len > f->size) f->size = off + len;
    mark(f, RAMFS_F_DIRTY);
    touch(f);
    sync_links(f);
    return true;
}

bool RamfsResize(RamNode *f, UINT32 len)
{
    if (f && !f->dir && f->out && !len && !ring_pins(f) && !RamfsReadOnly(f)) {   /* (emptied: nothing to read back) */
        f->out = 0;
        f->size = f->cap = 0;
        mark(f, RAMFS_F_DIRTY);
        touch(f);
        return true;
    }
    if (!f || f->dir || ring_pins(f) || RamfsReadOnly(f) || !RamfsFits(f, len) || !RamfsLoad(f) || !unshare(f) ||
        !reserve(f, len, true)) return false;
    if (ext(f)) set_dirty(f);
    if (len > f->size) memset(f->data + f->size, 0, len - f->size);
    f->size = len;
    mark(f, RAMFS_F_DIRTY);
    touch(f);
    sync_links(f);
    return true;
}

/* The memory past @f's contents goes back once nothing holds the file (an
 * appended file's buffer doubled as it grew): on drive C: it would stay
 * taken for as long as the file is kept, which is RAM.  (A save that has
 * the contents lent reads only @size bytes of them.) */
static void trim(RamNode *f)
{
    if (!f->data || ring_refs(f) > 0 || f->cap - f->size < 4096) return;
    if (!kresize(f->data, f->size ? f->size : 1)) return;      /* (a small buffer stays as it is) */
    f->cap = (UINT32)ksize(f->data);
    sync_links(f);
}

void RamfsRef(RamNode *n)   { if (n) __atomic_add_fetch(&n->refs, 1, __ATOMIC_RELAXED); }
void RamfsUnref(RamNode *n)
{
    if (!n) return;
    int left = __atomic_sub_fetch(&n->refs, 1, __ATOMIC_ACQ_REL);
    if (left < 0) { __atomic_add_fetch(&n->refs, 1, __ATOMIC_RELAXED); return; }
    if (!left && n->pending) {                      /* (deleted when the last holder lets go) */
        if (RamfsDelete(n)) return;
        n->pending = false;
    }
    if (!left && !n->dir) {
        if (ext(n)) unload(n);
        else { trim(n); n->used = RamfsSeconds(); }
    }
}
void RamfsPin(RamNode *f)
{
    if (!f) return;
    f->refs++;
    f->pins++;
    RamfsLoad(f);
}
void RamfsUnpin(RamNode *f) { if (f && f->pins > 0) { f->pins--; RamfsUnref(f); } }

bool RamfsDelete(RamNode *n)
{
    if (!n || !n->parent || n->refs > 0 || RamfsReadOnly(n)) return false;
    if (n->dir && (!RamfsLoad(n) || n->child)) return false;
    RamNode **pp = &n->parent->child;
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (!*pp) return false;
    if (ext(n)) {
        Drive *d = drive_of(n);
        bkl_acquire();
        bool ok = d->src->remove(d->vol, n->parent->xref, n->xref, n->name);
        bkl_release();
        if (!ok) return false;
        if ((n->xflags & RAMFS_X_DIRTY) && !n->link) { n->xflags &= (UINT8)~RAMFS_X_DIRTY; __atomic_sub_fetch(&g_xdirty, 1, __ATOMIC_RELAXED); }
    }
    report_seeds(n);
    mark(n->parent, RAMFS_F_DIRTYDIR);
    *pp = n->next;
    if (n->link) leave_ring(n);                     /* its other names keep the contents */
    else { release_data(n, n->data); kfree(n->sd); }
    kfree(n);
    return true;
}

bool RamfsDeleteWhenFree(RamNode *n)
{
    if (!n || !n->parent || RamfsReadOnly(n)) return false;
    if (n->refs > 0) { n->pending = true; return true; }
    return RamfsDelete(n);
}

bool RamfsRename(RamNode *n, RamNode *dir, const char *name, bool replace)
{
    if (!n || !n->parent || !dir || !dir->dir || !name || !*name) return false;
    if (RamfsReadOnly(n) || RamfsReadOnly(dir)) return false;
    if (ext(n) != ext(dir) || (ext(n) && drive_of(n) != drive_of(dir))) return false;   /* (another volume) */
    size_t len = strlen(name);
    if (len >= RAMFS_NAME_MAX || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    for (size_t i = 0; i < len; i++)
        if (is_sep(name[i]) || name[i] == ':') return false;
    for (RamNode *a = dir; a; a = a->parent)
        if (a == n) return false;                   /* into itself or a descendant */
    RamNode *old = RamfsFind(dir, name);
    if (old && old != n) {
        if (!replace || old->dir || n->dir) return false;
        if (!RamfsDelete(old)) return false;
    }
    RamNode **pp = &n->parent->child;               /* unlink */
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (!*pp) return false;
    if (ext(n)) {
        Drive *d = drive_of(n);
        bkl_acquire();
        bool ok = d->src->rename(d->vol, n->parent->xref, n->xref, n->name, dir->xref, name);
        bkl_release();
        if (!ok) return false;
    }
    report_seeds(n);
    mark(n->parent, RAMFS_F_DIRTYDIR);
    *pp = n->next;
    memcpy(n->name, name, len + 1);
    n->parent = dir;
    pp = &dir->child;                               /* insert in order */
    while (*pp && sorts_before(*pp, n)) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    mark(dir, RAMFS_F_DIRTYDIR);
    mark_moved(n);
    return true;
}

RamNode *RamfsLink(RamNode *f, RamNode *dir, const char *name)
{
    if (!f || f->dir || !f->parent || !dir || !dir->dir || !name || !*name) return NULL;
    if (RamfsReadOnly(f) || RamfsReadOnly(dir)) return NULL;
    if (ext(f) != ext(dir) || (ext(f) && drive_of(f) != drive_of(dir))) return NULL;   /* (another volume) */
    size_t len = strlen(name);
    if (len >= RAMFS_NAME_MAX || !strcmp(name, ".") || !strcmp(name, "..")) return NULL;
    for (size_t i = 0; i < len; i++)
        if (is_sep(name[i]) || name[i] == ':') return NULL;
    if (RamfsFind(dir, name)) return NULL;
    if (!ext(f) && !RamfsLoad(f)) return NULL;      /* (names share contents in memory) */
    RamNode *n = kzalloc(sizeof(RamNode));
    if (!n) return NULL;
    memcpy(n->name, name, len + 1);
    n->parent = dir;
    if (ext(f)) {                                   /* on a mounted volume: on its disk first */
        Drive *d = drive_of(f);
        bool ok = d->src->link != NULL;
        if (ok) {
            bkl_acquire();
            ok = d->src->link(d->vol, f->xref, dir->xref, name);
            bkl_release();
        }
        if (!ok) { kfree(n); return NULL; }
        n->xflags = RAMFS_X_EXTERN;
        n->xref = f->xref;
    } else
        n->pflags = g_mode == RAMFS_SEEDING ? RAMFS_F_SEED : g_mode == RAMFS_INSTALLING ? RAMFS_F_SEALED : 0;
    n->link = f->link ? f->link : f;                /* into the ring, sharing the file */
    f->link = n;
    sync_links(f);
    RamNode **pp = &dir->child;
    while (*pp && sorts_before(*pp, n)) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    mark(n, RAMFS_F_DIRTY);
    mark(dir, RAMFS_F_DIRTYDIR);
    return n;
}

static RamNode *resolve(RamNode *cwd, const char *path, bool *unloaded);

RamNode *RamfsResolve(RamNode *cwd, const char *path) { return resolve(cwd, path, NULL); }

RamNode *RamfsLookup(RamNode *cwd, const char *path, bool *unloaded)
{
    *unloaded = false;
    return resolve(cwd, path, unloaded);
}

/* @unloaded NULL: load directories as needed */
static RamNode *resolve(RamNode *cwd, const char *path, bool *unloaded)
{
    RamNode *cur = cwd ? cwd : &g_root;
    if (!path) return NULL;

    /* Drive prefix / leading separator → absolute (on the current drive) */
    if (((path[0] | 0x20) >= 'a' && (path[0] | 0x20) <= 'z') && path[1] == ':') {
        if (!(cur = RamfsDriveRoot(path[0]))) return NULL;
        path += 2;
    }
    if (is_sep(*path)) cur = top_of(cur);

    char part[RAMFS_NAME_MAX];
    while (*path) {
        while (is_sep(*path)) path++;
        if (!*path) break;
        int n = 0;
        while (*path && !is_sep(*path)) {
            if (n >= RAMFS_NAME_MAX - 1) return NULL;
            part[n++] = *path++;
        }
        part[n] = '\0';
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..")) { if (cur->parent) cur = cur->parent; continue; }
        if (unloaded && cur->dir && (cur->xflags & RAMFS_X_EXTERN) && !(cur->xflags & RAMFS_X_LISTED)) {
            *unloaded = true;
            return NULL;
        }
        cur = unloaded ? (cur->dir ? find_in(cur, part) : NULL) : RamfsFind(cur, part);
        if (!cur) return NULL;
    }
    return cur;
}

void RamfsPath(const RamNode *node, char *buf, int cap)
{
    if (!buf || cap < 4) return;
    /* Collect ancestors, then emit root-first */
    const RamNode *chain[32];
    int depth = 0;
    for (const RamNode *n = node; n && n->parent && depth < 32; n = n->parent)
        chain[depth++] = n;
    int pos = 0;
    buf[pos++] = RamfsDriveLetter(node); buf[pos++] = ':'; buf[pos++] = '\\';
    for (int i = depth - 1; i >= 0; i--) {
        for (const char *s = chain[i]->name; *s && pos < cap - 1; s++) buf[pos++] = *s;
        if (i > 0 && pos < cap - 1) buf[pos++] = '\\';
    }
    buf[pos] = '\0';
}

/* -----------------------------------------------------------------------
 * Seed contents
 * ----------------------------------------------------------------------- */
static void seed_file(const char *dir_path, const char *name, const char *text)
{
    RamNode *d = RamfsResolve(NULL, dir_path);
    RamNode *f = d ? RamfsCreate(d, name, false) : NULL;
    if (f) RamfsWrite(f, text, (UINT32)strlen(text));
}

static void seed_dir(const char *dir_path, const char *name)
{
    RamNode *d = RamfsResolve(NULL, dir_path);
    if (d) RamfsCreate(d, name, true);
}

void RamfsInit(void)
{
    memset(&g_root, 0, sizeof(g_root));
    g_root.dir = true;
    g_root.drive = 'C';
    g_mode = RAMFS_SEEDING;

    seed_dir("\\", "Documents");
    seed_dir("\\", "Downloads");
    seed_dir("\\", "Pictures");
    seed_dir("\\", "Personal");
    seed_dir("\\", "Projects");
    seed_dir("\\", "Windows");
    seed_dir("\\Windows", "System32");
    seed_dir("\\Projects", "Kandaka");

    seed_file("\\Documents", "Welcome.txt",
        "Welcome to Kandaka!\n"
        "\n"
        "Things to try:\n"
        "  - Open Terminal from the dock and type 'help'.\n"
        "  - Drag windows by their title bar; double-click it to maximize.\n"
        "  - Browse files in File Explorer and double-click one to open it.\n"
        "  - Edit this file in Notepad and press Ctrl+S to save.\n"
        "\n"
        "Your files are kept on the computer's disk, so they are still\n"
        "here after a restart (when Kandaka finds a disk it can use).\n");
    seed_file("\\Documents", "Shopping list.txt",
        "Milk\nEggs\nCoffee\nBread\n");
    seed_file("\\Personal", "Ideas.txt",
        "- Learn how an OS kernel schedules threads\n"
        "- Build a tiny game for Kandaka\n");
    seed_file("\\Projects\\Kandaka", "Roadmap.txt",
        "Phase 8   Interactive desktop            done\n"
        "Phase 9   Run a real .exe in user mode   next\n"
        "Phase 10  Win32 GUI subsystem\n"
        "Phase 11  Disk drivers and filesystems\n");
    seed_file("\\Windows", "win.ini",
        "; for 16-bit app support\n[fonts]\n[extensions]\n[mci extensions]\n[files]\n");
    seed_file("\\Windows\\System32", "README.txt",
        "System files will live here once Kandaka can load real DLLs.\n");

    kprintf("[RAMFS] Drive C: ready (RAM disk)\n");
}
