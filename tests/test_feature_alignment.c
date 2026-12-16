#include <errno.h>
#include <fcntl.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ntfs-3g/volume.h>
#include <ntfs-3g/inode.h>
#include <ntfs-3g/attrib.h>
#include <ntfs-3g/dir.h>
#include <ntfs-3g/unistr.h>
#include <ntfs-3g/security.h>
#include <ntfs-3g/ea.h>
#include "ntfs_fskit.h"

typedef struct { int fd, writes, syncs, fail_reads, fail_write_at, faulted; int64_t size; } device;
static int checks, failures;
#define CHECK(ok, message) do { checks++; if (!(ok)) { failures++; \
    fprintf(stderr, "FAIL: %s (errno=%d)\n", message, errno); } else printf("PASS: %s\n", message); } while (0)
static void require(int ok, const char *message) {
    if (!ok) { fprintf(stderr, "Fixture failure: %s (errno=%d)\n", message, errno); exit(2); }
}
int64_t nfsk_block_pread(void *p, void *buf, int64_t off, int64_t len) {
    device *d = p;
    if (d->fail_reads) { errno = EIO; return -1; }
    return pread(d->fd, buf, (size_t)len, off);
}
int64_t nfsk_block_pwrite(void *p, const void *buf, int64_t off, int64_t len) {
    device *d = p; d->writes++;
    if (d->fail_write_at && d->writes == d->fail_write_at) {
        if (getenv("NFSK_TRACE_FAULT")) {
            void *frames[24];
            backtrace_symbols_fd(frames, backtrace(frames, 24), STDERR_FILENO);
        }
        d->faulted++; errno = EIO; return -1;
    }
    return pwrite(d->fd, buf, (size_t)len, off);
}
int nfsk_block_sync(void *p) { device *d = p; d->syncs++; return fsync(d->fd) ? -errno : 0; }
uint64_t nfsk_block_total_bytes(void *p) { return ((device *)p)->size; }
uint32_t nfsk_block_sector_size(void *p) { (void)p; return 512; }
int nfsk_block_is_writable(void *p) { (void)p; return 1; }

static uint64_t create(ntfs_fskit_volume *v, uint64_t parent, const char *name, uint32_t type) {
    int error = 0;
    uint64_t ino = nfsk_create(v, parent, name, type, &error);
    require(ino != 0, name);
    return ino;
}
static uint64_t lookup(ntfs_fskit_volume *v, uint64_t parent, const char *name) {
    int error = 0;
    return nfsk_lookup(v, parent, name, &error);
}
static int has_payload(ntfs_fskit_volume *v, uint64_t ino, const char *text) {
    char bytes[64] = {0}; int error = 0;
    return nfsk_read(v, ino, 0, bytes, sizeof bytes, &error) == (int64_t)strlen(text) && !strcmp(bytes, text);
}
static int retained_names(void *p, const char *name, uint64_t ino, uint32_t type, int64_t cookie) {
    (void)ino; (void)type; (void)cookie;
    if (!strncmp(name, ".xntfs-open-", 12)) (*(int *)p)++;
    return 0;
}
static int retained_attributes(void *p, const char *name, const nfsk_attr_t *a, int64_t cookie) {
    return retained_names(p, name, a->ino, a->type, cookie);
}
static void check_retention_visibility(ntfs_fskit_volume *v, int expected, const char *message) {
    int names = 0, attributes = 0;
    CHECK(nfsk_readdir(v, NFSK_ROOT_INO, 0, &names, retained_names) == 0 &&
          nfsk_readdir_attributes(v, NFSK_ROOT_INO, 0, &attributes, retained_attributes) == 0 &&
          names == expected && attributes == expected, message);
}
static void check_retention_lifetime(ntfs_fskit_volume *v, device *d) {
    /* Multiple owners and ordinary records distinguish an anchor count from an
     * open count or a Boolean. Exercise failure/reopen/sync before final release. */
    for (int cycle = 0; cycle < 8; cycle++) {
        uint64_t refs[3]; int error = 0; nfsk_attr_t a;
        uint64_t ordinary = create(v, NFSK_ROOT_INO, "OrdinaryOpen", NFSK_TYPE_FILE);
        uint64_t parent = create(v, NFSK_ROOT_INO, "LiveOpenDirectory", NFSK_TYPE_DIR);
        require(nfsk_open_item(v, ordinary) == 0 && nfsk_open_item(v, parent) == 0,
                "ordinary opens among retention owners");
        CHECK(nfsk_getattr(v, ordinary, &a) == 0 && a.nlink == 1 &&
              nfsk_getattr(v, parent, &a) == 0 && a.nlink == 1,
              "anchorless open file and directory keep their visible link counts");
        for (int i = 0; i < 3; i++) {
            char name[32]; snprintf(name, sizeof name, "Retained-%d", i);
            refs[i] = create(v, NFSK_ROOT_INO, name, NFSK_TYPE_FILE);
            require(nfsk_write(v, refs[i], 0, "retained", 8, &error) == 8 &&
                    nfsk_open_item(v, refs[i]) == 0 && nfsk_remove(v, NFSK_ROOT_INO, name) == 0,
                    "multiple retained payloads");
        }
        CHECK(nfsk_getattr(v, ordinary, &a) == 0 && a.nlink == 1 &&
              nfsk_getattr(v, parent, &a) == 0 && a.nlink == 1,
              "other retained inodes do not change a live open item's link count");
        for (int i = 0; i < 3; i++)
            CHECK(nfsk_getattr(v, refs[i], &a) == 0 && a.nlink == 0,
                  "each retained inode reports zero visible links");
        uint64_t child = nfsk_create(v, parent, "Child", NFSK_TYPE_FILE, &error);
        uint64_t soft = nfsk_symlink(v, parent, "Soft", "Child", &error);
        CHECK(child && soft && nfsk_link(v, ordinary, parent, "Hard", &error) == 0,
              "a live open directory accepts create, symlink and hardlink while other anchors exist");
        CHECK(nfsk_getattr(v, ordinary, &a) == 0 && a.nlink == 2 &&
              lookup(v, parent, "Hard") == ordinary,
              "an ordinary open inode reports both hard links alongside retained inodes");
        require(nfsk_remove(v, parent, "Child") == 0 && nfsk_remove(v, parent, "Soft") == 0 &&
                nfsk_remove(v, parent, "Hard") == 0, "remove live directory children");
        CHECK(nfsk_getattr(v, ordinary, &a) == 0 && a.nlink == 1,
              "removing the extra hard link restores the ordinary link count");
        check_retention_visibility(v, 0, "multiple retention links hidden in both enumeration modes");
        CHECK(nfsk_close_item(v, refs[1]) == 0 && nfsk_getattr(v, refs[1], &a) == -ENOENT,
              "middle retention owner reclaimed independently");
        check_retention_visibility(v, 0, "closing one owner keeps remaining links hidden");
        d->fail_reads = 1;
        CHECK(nfsk_close_item(v, refs[0]) == -EIO, "failed owner release reports read error");
        d->fail_reads = 0;
        CHECK(nfsk_getattr(v, refs[0], &a) == 0 && a.nlink == 0 &&
              nfsk_getattr(v, ordinary, &a) == 0 && a.nlink == 1,
              "failed close retains only its owner's zero-link metadata");
        check_retention_visibility(v, 0, "failed owner release keeps all remaining links hidden");
        CHECK(nfsk_open_item(v, refs[0]) == 0 && nfsk_sync(v) == 0 &&
              nfsk_getattr(v, refs[0], &a) == 0 && a.nlink == 0 && has_payload(v, refs[0], "retained"),
              "reopen after failed close prevents sync from reclaiming a live item");
        CHECK(nfsk_close_item(v, refs[2]) == 0 && nfsk_close_item(v, ordinary) == 0,
              "closing another owner and an ordinary record preserves the last owner");
        check_retention_visibility(v, 0, "ordinary close does not expose the last retained link");
        CHECK(nfsk_close_item(v, refs[0]) == 0 && nfsk_close_item(v, refs[0]) == 0 &&
              nfsk_getattr(v, refs[0], &a) == -ENOENT, "last owner and repeated close release exactly once");
        require(nfsk_remove(v, NFSK_ROOT_INO, "OrdinaryOpen") == 0, "remove ordinary open fixture");
        require(nfsk_close_item(v, parent) == 0 &&
                nfsk_remove(v, NFSK_ROOT_INO, "LiveOpenDirectory") == 0, "close ordinary directory fixture");
        check_retention_visibility(v, 0, "all owners reclaimed before next lifetime cycle");
    }
    const char *fake = ".xntfs-open-user-file";
    uint64_t ordinary = create(v, NFSK_ROOT_INO, fake, NFSK_TYPE_FILE);
    CHECK(lookup(v, NFSK_ROOT_INO, fake) == ordinary, "a user filename with retention prefix remains accessible");
    check_retention_visibility(v, 1, "retention prefix alone never hides a user file");
    uint64_t retained = create(v, NFSK_ROOT_INO, "AlongsideUserFile", NFSK_TYPE_FILE);
    require(nfsk_open_item(v, retained) == 0 && nfsk_remove(v, NFSK_ROOT_INO, "AlongsideUserFile") == 0,
            "anchor alongside same-prefix user file");
    check_retention_visibility(v, 1, "only the owned anchor is hidden alongside a same-prefix user file");
    CHECK(lookup(v, NFSK_ROOT_INO, ".XNTFS-OPEN-USER-FILE") == ordinary && nfsk_close_item(v, retained) == 0,
          "same-prefix user lookup preserves case-insensitive matching");
    require(nfsk_remove(v, NFSK_ROOT_INO, fake) == 0, "remove same-prefix fixture");
}
/* Independent Linux-style EA records. All four names are six bytes long.
 * Include non-zero padding and an unrelated entry to catch list rewrites. */
static void ea_record(u8 *p, const char *key, u32 value) {
    const u8 header[] = {20, 0, 0, 0, 0, 6, 4, 0};
    memcpy(p, header, 8);
    memcpy(p + 8, key, 7);
    le32 encoded = cpu_to_le32(value);
    memcpy(p + 15, &encoded, 4);
    p[19] = 0;
}
/* Seed with libntfs before mounting through the bridge. After unmounting,
 * compare both attributes byte-for-byte with a separate read-only observer. */
static void native_ea(ntfs_volume *volume, ntfs_inode *root, const char *name, int type,
                      const u8 *bytes, int size, int packed, int required) {
    EA_INFORMATION info = { cpu_to_le16(packed), cpu_to_le16(required), cpu_to_le32(size) };
    if (root) {
        ntfschar *wide = NULL;
        int len = ntfs_mbstoucs(name, &wide);
        ntfs_inode *ni = ntfs_create(root, const_cpu_to_le32(0), wide, len, type);
        free(wide);
        require(ni && !ntfs_attr_add(ni, AT_EA_INFORMATION, AT_UNNAMED, 0, (u8 *)&info, sizeof info) &&
                !ntfs_attr_add(ni, AT_EA, AT_UNNAMED, 0, bytes, size) &&
                !ntfs_inode_close_in_dir(ni, root), name);
        return;
    }
    ntfs_inode *ni = ntfs_pathname_to_inode(volume, NULL, name);
    require(ni != NULL, name);
    if (size) {
        u8 actual[8192 + 20];
        EA_INFORMATION read_info;
        ntfs_attr *attr = ntfs_attr_open(ni, AT_EA_INFORMATION, AT_UNNAMED, 0);
        CHECK(attr && ntfs_attr_pread(attr, 0, sizeof read_info, &read_info) == sizeof read_info &&
              !memcmp(&info, &read_info, sizeof info) &&
              ntfs_get_ntfs_ea(ni, (char *)actual, sizeof actual) == size &&
              !memcmp(bytes, actual, size), name);
        if (attr) ntfs_attr_close(attr);
    } else {
        CHECK(!ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0) &&
              !ntfs_attr_exist(ni, AT_EA_INFORMATION, AT_UNNAMED, 0), name);
    }
    require(!ntfs_inode_close(ni), "close mode observer");
}

static void native_modes(ntfs_volume *volume, ntfs_inode *root) {
    u8 bytes[8192 + 20];
    ea_record(bytes, "$LXUID", 1000);
    ea_record(bytes + 20, "$LXGID", 100);
    ea_record(bytes + 40, "VENDOR", 0x11223344);
    bytes[59] = 0xa5;
    ea_record(bytes + 60, "$LXMOD", S_IFREG | (root ? 06751 : 0600));
    native_ea(volume, root, "LinuxFile", S_IFREG, bytes, 80, 60, 0);
    ea_record(bytes + 60, "$LXMOD", S_IFDIR | (root ? 0750 : 0701));
    native_ea(volume, root, "LinuxFolder", S_IFDIR, bytes, 80, 60, 0);
    ea_record(bytes + 60, "$LXMOD", S_IFDIR | 0777);
    native_ea(volume, root, "ForeignMode", S_IFREG, bytes, 80, 60, 0);
    ea_record(bytes + 60, "$LXMOD", S_IFREG | 0777);
    ea_record(bytes + 80, "$LXMOD", S_IFREG | 0700);
    native_ea(volume, root, "DuplicateMode", S_IFREG, bytes, 100, 75, 0);
    bytes[80] = 4; /* Invalid record after an otherwise valid mode. */
    native_ea(volume, root, "MalformedEA", S_IFREG, bytes, 100, 75, 0);
    ea_record(bytes + 60, "$LXMOD", S_IFREG | 0755);
    if (root) bytes[40] = 0; /* alternate final-entry convention */
    native_ea(volume, root, "OtherEA", S_IFREG, bytes, root ? 60 : 80, root ? 45 : 60, 0);

    memset(bytes, 0x5a, 8192);
    const u8 vendor[] = {0, 32, 0, 0, NEED_EA, 6, 0xf0, 0x1f, 'V','E','N','D','O','R',0};
    memcpy(bytes, vendor, sizeof vendor);
    ea_record(bytes + 8192, "$LXMOD", S_IFREG | 0640);
    native_ea(volume, root, "LargeEA", S_IFREG, bytes, root ? 8192 : 8212, root ? 8187 : 8202, 1);
    if (!root) {
        native_ea(volume, NULL, "DefaultFile", S_IFREG, NULL, 0, 0, 0);
        native_ea(volume, NULL, "DefaultFolder", S_IFDIR, NULL, 0, 0, 0);
        ea_record(bytes, "$LXMOD", S_IFREG | 0010);
        native_ea(volume, NULL, "Metadata", S_IFREG, bytes, 20, 15, 0);
    }
}

static void prepare_native(const char *path) {
    ntfs_volume *volume = ntfs_mount(path, NTFS_MNT_NONE);
    require(volume != NULL && ntfs_volume_get_free_space(volume) == 0, "native fixture mount");
    ntfs_inode *root = ntfs_inode_open(volume, FILE_root);
    require(root != NULL, "native root fixture");
    root->flags |= FILE_ATTR_HIDDEN | FILE_ATTR_SYSTEM;
    ntfs_inode_mark_dirty(root);
    NInoFileNameSetDirty(root);
    ntfschar *name = NULL, *target = NULL;
    int length = ntfs_mbstoucs("LongOpenName.txt", &name);
    ntfs_inode *file = ntfs_create(root, const_cpu_to_le32(0), name, length, S_IFREG);
    free(name); name = NULL;
    require(file && ntfs_set_ntfs_dos_name(file, root, "LONGOP~1.TXT", 12, 0) == 0, "long and DOS names (consumes both inodes)");
    root = ntfs_inode_open(volume, FILE_root);
    volume->special_files = NTFS_FILES_INTERIX;
    length = ntfs_mbstoucs("InterixLink", &name);
    int target_length = ntfs_mbstoucs("Metadata", &target);
    file = ntfs_create_symlink(root, const_cpu_to_le32(0), name, length, target, target_length);
    free(name); free(target); name = NULL;
    require(file && ntfs_inode_close_in_dir(file, root) == 0, "Interix symlink fixture");
    for (int directory = 0; directory < 2; directory++) {
        length = ntfs_mbstoucs(directory ? "PreservedFlagsDirectory" : "PreservedFlagsFile", &name);
        file = ntfs_create(root, const_cpu_to_le32(0), name, length, directory ? S_IFDIR : S_IFREG);
        free(name); name = NULL;
        require(file != NULL, "flag preservation fixture");
        u32 flags = le32_to_cpu(file->flags | FILE_ATTR_HIDDEN | FILE_ATTR_READONLY | FILE_ATTR_ARCHIVE |
                               FILE_ATTR_NOT_CONTENT_INDEXED | FILE_ATTR_OFFLINE);
        if (directory) flags |= le32_to_cpu(FILE_ATTR_COMPRESSED);
        require(ntfs_set_ntfs_attrib(file, (const char *)&flags, sizeof flags, 0) == 0 &&
                ntfs_inode_close_in_dir(file, root) == 0, "native fixture flags");
    }
    native_modes(volume, root);
    require(ntfs_inode_close(root) == 0 && ntfs_umount(volume, FALSE) == 0, "close native fixtures");
}
static uint32_t read_native_flags(const char *path, const char *name) {
    ntfs_volume *volume = ntfs_mount(path, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    require(volume != NULL, "read-only flags observer");
    ntfs_inode *file = ntfs_pathname_to_inode(volume, NULL, name);
    require(file != NULL, "native flags inode");
    uint32_t flags = le32_to_cpu(file->flags);
    require(ntfs_inode_close(file) == 0 && ntfs_umount(volume, FALSE) == 0, "close flags observer");
    return flags;
}
static uint32_t read_native_root_flags(const char *path) {
    ntfs_volume *volume = ntfs_mount(path, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    require(volume != NULL, "read-only root observer");
    ntfs_inode *root = ntfs_inode_open(volume, FILE_root);
    require(root != NULL, "read native root flags");
    uint32_t flags = le32_to_cpu(root->flags);
    require(ntfs_inode_close(root) == 0 && ntfs_umount(volume, FALSE) == 0, "close root observer");
    return flags;
}
static int find_retention(void *p, const ntfschar *name, int length, int name_type,
                          s64 position, MFT_REF ref, unsigned type) {
    (void)name_type; (void)position; (void)ref; (void)type;
    char *text = NULL;
    require(ntfs_ucstombs(name, length, &text, 0) >= 0, "native directory name");
    if (!strncmp(text, ".xntfs-open-", 12)) snprintf(p, 96, "%s", text);
    free(text);
    return 0;
}
static void read_retention_name(const char *path, char name[96]) {
    /* The bridge is idle and synchronized while this independent, read-only
     * view inspects the actual on-disk name, bypassing bridge filtering. */
    ntfs_volume *volume = ntfs_mount(path, NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    require(volume != NULL, "read-only observer");
    ntfs_inode *root = ntfs_inode_open(volume, FILE_root);
    s64 position = 0;
    name[0] = 0;
    require(root && ntfs_readdir(root, &position, name, find_retention) == 0 && *name, "find on-disk retention link");
    require(ntfs_inode_close(root) == 0 && ntfs_umount(volume, FALSE) == 0, "close read-only observer");
}
static void check_retention_teardown(device *d, const char *path) {
    int error = 0; nfsk_attr_t a;
    for (int fail = 0; fail <= 1; fail++) {
        ntfs_fskit_volume *v = nfsk_mount(d, false, &error);
        require(v != NULL, "mount retention teardown fixture");
        uint64_t refs[2];
        for (int i = 0; i < 2; i++) {
            char name[32]; snprintf(name, sizeof name, "Teardown-%d", i);
            refs[i] = create(v, NFSK_ROOT_INO, name, NFSK_TYPE_FILE);
            require(nfsk_write(v, refs[i], 0, "teardown", 8, &error) == 8 &&
                    nfsk_open_item(v, refs[i]) == 0 && nfsk_remove(v, NFSK_ROOT_INO, name) == 0,
                    "teardown retained payload");
        }
        require(nfsk_sync(v) == 0, "persist live teardown anchors");
        d->fail_reads = fail;
        CHECK(nfsk_umount(v) == (fail ? -EIO : 0), "final release reports retention cleanup outcome");
        d->fail_reads = 0;
        v = nfsk_mount(d, true, &error); require(v != NULL, "read-only reopen after final release");
        check_retention_visibility(v, fail ? 2 : 0, "fresh volume exposes only unreclaimed recovery links");
        for (int i = 0; i < 2; i++) {
            CHECK(fail ? (nfsk_getattr(v, refs[i], &a) == 0 && a.nlink == 1 && has_payload(v, refs[i], "teardown"))
                       : nfsk_getattr(v, refs[i], &a) == -ENOENT,
                  "reopened image preserves failed-release payload or confirms successful reclamation");
        }
        require(nfsk_umount(v) == 0, "close read-only retention observer");
        if (fail) {
            v = nfsk_mount(d, false, &error); require(v != NULL, "mount recovery cleanup fixture");
            for (int i = 0; i < 2; i++) {
                char name[96]; read_retention_name(path, name);
                require(nfsk_remove(v, NFSK_ROOT_INO, name) == 0 && nfsk_sync(v) == 0, "clean explicit recovery fixture");
            }
            require(nfsk_umount(v) == 0, "close recovered fixture");
        }
    }
}
static uint64_t checksum(device *d) {
    unsigned char bytes[65536]; uint64_t sum = 14695981039346656037ULL;
    for (int64_t off = 0; off < d->size;) {
        ssize_t got = pread(d->fd, bytes, sizeof bytes, off);
        require(got > 0, "read checksum");
        for (ssize_t i = 0; i < got; i++) sum = (sum ^ bytes[i]) * 1099511628211ULL;
        off += got;
    }
    return sum;
}
static void check_read_only(device *d, int expected, const char *message) {
    uint64_t before = checksum(d);
    int reason = -1;
    d->writes = d->syncs = 0;
    int rc = nfsk_quick_check(d, &reason);
    CHECK((expected == NFSK_CHECK_CLEAN ? rc == 0 : rc < 0) && reason == expected, message);
    CHECK(d->writes == 0 && d->syncs == 0 && checksum(d) == before, "check neither writes, syncs nor changes image bytes");
}

static void check_cases(device *d, const char *path) {
    check_read_only(d, NFSK_CHECK_CLEAN, "clean volume passes real read-only preflight");
    d->fail_reads = 1;
    check_read_only(d, NFSK_CHECK_METADATA, "backend read failure does not pass preflight");
    d->fail_reads = 0;
    unsigned char boot[512], damaged[512] = {0};
    require(pread(d->fd, boot, sizeof boot, 0) == sizeof boot, "save boot sector");
    require(pwrite(d->fd, damaged, sizeof damaged, 0) == sizeof damaged, "damage boot copy");
    check_read_only(d, NFSK_CHECK_METADATA, "invalid boot sector fails preflight");
    require(pwrite(d->fd, boot, sizeof boot, 0) == sizeof boot, "restore boot copy");

    ntfs_volume *volume = ntfs_mount(path, NTFS_MNT_NONE);
    require(volume != NULL, "prepare volume flags");
    le16 original_flags = volume->flags;
    require(ntfs_volume_write_flags(volume, original_flags | VOLUME_IS_DIRTY) == 0, "mark disposable volume dirty");
    require(ntfs_umount(volume, FALSE) == 0, "persist dirty flag");
    check_read_only(d, NFSK_CHECK_DIRTY, "dirty volume is not falsely declared clean");
    volume = ntfs_mount(path, NTFS_MNT_NONE);
    require(volume && ntfs_volume_write_flags(volume, original_flags) == 0, "restore disposable flags");
    ntfs_inode *log = ntfs_inode_open(volume, FILE_LogFile);
    require(log != NULL, "open fixture journal");
    ntfs_attr *data = ntfs_attr_open(log, AT_DATA, AT_UNNAMED, 0);
    require(data != NULL, "open journal data");
    LCN lcn = ntfs_attr_vcn_to_lcn(data, 0);
    require(lcn >= 0, "find fixture journal sector");
    off_t journal = lcn << volume->cluster_size_bits;
    ntfs_attr_close(data);
    require(ntfs_inode_close(log) == 0 && ntfs_umount(volume, FALSE) == 0, "close journal fixture");
    unsigned char old_log[512];
    require(pread(d->fd, old_log, sizeof old_log, journal) == sizeof old_log, "save journal sector");
    require(pwrite(d->fd, damaged, sizeof damaged, journal) == sizeof damaged, "damage journal copy");
    check_read_only(d, NFSK_CHECK_JOURNAL, "invalid journal is not silently reset or accepted");
    require(pwrite(d->fd, old_log, sizeof old_log, journal) == sizeof old_log, "restore journal copy");

    int error = 0;
    ntfs_fskit_volume *v = nfsk_mount(d, false, &error);
    require(v != NULL, "prepare hibernation fixture");
    uint64_t hiber = create(v, NFSK_ROOT_INO, "hiberfil.sys", NFSK_TYPE_FILE);
    char header[4096] = "hibr";
    require(nfsk_write(v, hiber, 0, header, sizeof header, &error) == sizeof header, "write hibernation marker");
    nfsk_umount(v);
    check_read_only(d, NFSK_CHECK_HIBERNATED, "hibernated Windows volume fails writable preflight");
}

static int allocation_fault(device *d, int nth, int nonresident) {
    int error = 0;
    ntfs_fskit_volume *v = nfsk_mount(d, false, &error);
    require(v != NULL, "mount allocation fault fixture");
    uint64_t ino = create(v, NFSK_ROOT_INO, "AllocationFault", NFSK_TYPE_FILE);
    size_t length = nonresident ? 8192 : 7;
    char payload[8192], actual[8192];
    memset(payload, 0x5a, sizeof payload);
    require(nfsk_write(v, ino, 0, payload, length, &error) == (int64_t)length && nfsk_sync(v) == 0, "persist original payload");
    d->writes = 0; d->fail_write_at = nth;
    int64_t rc = nfsk_preallocate(v, ino, 0, 1024 * 1024, true);
    d->fail_write_at = 0;
    printf("Fault case: %s write %d, injected=%d, result=%lld\n", nonresident ? "nonresident" : "resident", nth, d->faulted, rc);
    CHECK(!d->faulted || rc < 0, "allocation write failure is reported");
    (void)nfsk_sync(v);
    (void)nfsk_sync(v);
    nfsk_umount(v);
    v = nfsk_mount(d, true, &error);
    require(v != NULL, "read-only reopen after allocation failure");
    nfsk_attr_t attributes;
    CHECK(nfsk_getattr(v, ino, &attributes) == 0 && attributes.size == length,
          "allocation failure never exposes extended logical EOF after remount");
    CHECK(nfsk_read(v, ino, 0, actual, sizeof actual, &error) == (int64_t)length && !memcmp(payload, actual, length),
          "allocation failure preserves original payload after remount");
    nfsk_umount(v);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc != 2 && argc != 4) return 2;
    device d = { .fd = open(argv[1], O_RDWR) };
    struct stat st;
    require(d.fd >= 0 && fstat(d.fd, &st) == 0 && S_ISREG(st.st_mode), "disposable regular image");
    d.size = st.st_size;
    require(ntfs_set_char_encoding("UTF-8") == 0, "UTF-8");
    if (argc == 4) {
        int result = allocation_fault(&d, atoi(argv[2]), atoi(argv[3]));
        close(d.fd);
        return result;
    }
    prepare_native(argv[1]);
    uint32_t root_flags = read_native_root_flags(argv[1]);
    int error = 0;
    ntfs_fskit_volume *v = nfsk_mount(&d, false, &error);
    require(v != NULL, "mount feature fixture");
    nfsk_attr_t a;

    nfsk_attr_t root_before;
    require(nfsk_getattr(v, NFSK_ROOT_INO, &root_before) == 0, "root attributes");
    CHECK(root_before.type == NFSK_TYPE_DIR && root_before.flags == 0,
          "NTFS hidden/system root is exposed as a visible volume");
    nfsk_metadata_t root_metadata = { .valid = NFSK_SET_FLAGS, .flags = 0 };
    int writes_before = d.writes;
    /* Attribute readback uses the bridge's normal inode synchronization path;
     * check setter writes before that readback. */
    CHECK(nfsk_set_metadata(v, NFSK_ROOT_INO, &root_metadata) == 0 && d.writes == writes_before &&
          nfsk_getattr(v, NFSK_ROOT_INO, &a) == 0 && a.flags == 0 &&
          a.ctime_sec == root_before.ctime_sec && a.ctime_nsec == root_before.ctime_nsec,
          "clearing the root hidden flag succeeds without writes or ctime changes");
    root_metadata.valid |= NFSK_SET_MTIME;
    root_metadata.mtime_sec = 946684790;
    CHECK(nfsk_set_metadata(v, NFSK_ROOT_INO, &root_metadata) == 0 &&
          nfsk_getattr(v, NFSK_ROOT_INO, &a) == 0 && a.flags == 0 && a.mtime_sec == 946684790,
          "clearing the root hidden flag still applies other requested metadata");
    root_metadata.flags = UF_HIDDEN;
    root_metadata.mtime_sec++;
    writes_before = d.writes;
    CHECK(nfsk_set_metadata(v, NFSK_ROOT_INO, &root_metadata) == -ENOTSUP && d.writes == writes_before &&
          nfsk_getattr(v, NFSK_ROOT_INO, &a) == 0 && a.flags == 0 &&
          a.mtime_sec == 946684790,
          "hiding the volume root is rejected before changing any metadata");
    root_metadata.flags = UF_IMMUTABLE;
    CHECK(nfsk_set_metadata(v, NFSK_ROOT_INO, &root_metadata) == -ENOTSUP,
          "root visibility policy does not accept unsupported flags");
    require(nfsk_sync(v) == 0, "synchronize root metadata for observer");
    CHECK(read_native_root_flags(argv[1]) == root_flags, "root NTFS flags remain unchanged on disk");

    uint64_t parent = create(v, NFSK_ROOT_INO, "LifetimeParent", NFSK_TYPE_DIR);
    uint64_t old = create(v, parent, "Old", NFSK_TYPE_FILE);
    CHECK(nfsk_write(v, old, 0, "old data", 8, &error) == 8 && nfsk_open_item(v, old) == 0 &&
          nfsk_open_item(v, old) == 0, "open notification is idempotent, not a descriptor count");
    CHECK(nfsk_remove(v, parent, "Old") == 0 && lookup(v, parent, "Old") == 0, "open unlink removes the visible name");
    CHECK(nfsk_getattr(v, old, &a) == 0 && a.nlink == 0 && has_payload(v, old, "old data"), "unlinked open item retains data and reports zero links");
    CHECK(nfsk_remove(v, NFSK_ROOT_INO, "LifetimeParent") == 0, "retention does not prevent removing original parent");
    CHECK(nfsk_write(v, old, 0, "new data", 8, &error) == 8 && has_payload(v, old, "new data"), "unlinked open item remains writable");
    int anchors = 0;
    CHECK(nfsk_readdir(v, NFSK_ROOT_INO, 0, &anchors, retained_names) == 0 && anchors == 0, "retention links are absent from enumeration");
    require(nfsk_sync(v) == 0, "synchronize retention link for observer");
    char anchor[96];
    read_retention_name(argv[1], anchor);
    CHECK(lookup(v, NFSK_ROOT_INO, anchor) == 0 && nfsk_remove(v, NFSK_ROOT_INO, anchor) == -ENOENT &&
          nfsk_rename(v, NFSK_ROOT_INO, anchor, NFSK_ROOT_INO, "Stolen") == -ENOENT &&
          nfsk_rename(v, NFSK_ROOT_INO, "LongOpenName.txt", NFSK_ROOT_INO, anchor) == -ENOENT,
          "even a known retention name cannot be looked up, removed or renamed");
    CHECK(nfsk_close_item(v, old) == 0 && nfsk_getattr(v, old, &a) == -ENOENT, "final close reclaims the unlinked item");
    CHECK(nfsk_close_item(v, old) == 0, "repeated final close is harmless");
    uint64_t dos = lookup(v, NFSK_ROOT_INO, "LongOpenName.txt");
    CHECK(dos && nfsk_open_item(v, dos) == 0 && nfsk_remove(v, NFSK_ROOT_INO, "LongOpenName.txt") == 0 &&
          nfsk_getattr(v, dos, &a) == 0 && a.nlink == 0 && nfsk_close_item(v, dos) == 0 && nfsk_getattr(v, dos, &a) == -ENOENT,
          "deleting a WIN32/DOS name pair retains its open inode until final close");

    old = create(v, NFSK_ROOT_INO, "OpenDestination", NFSK_TYPE_FILE);
    uint64_t source = create(v, NFSK_ROOT_INO, "RenameSource", NFSK_TYPE_FILE);
    require(nfsk_write(v, old, 0, "old", 3, &error) == 3 && nfsk_write(v, source, 0, "source", 6, &error) == 6, "rename payloads");
    CHECK(nfsk_open_item(v, old) == 0 && nfsk_rename(v, NFSK_ROOT_INO, "RenameSource", NFSK_ROOT_INO, "OpenDestination") == 0,
          "overwrite rename retains an open destination");
    CHECK(lookup(v, NFSK_ROOT_INO, "OpenDestination") == source && has_payload(v, source, "source") && has_payload(v, old, "old"),
          "new pathname and old open handle expose their distinct payloads");
    CHECK(nfsk_close_item(v, old) == 0 && nfsk_getattr(v, old, &a) == -ENOENT, "overwritten destination is reclaimed at final close");

    uint64_t hard = create(v, NFSK_ROOT_INO, "OpenHardLink", NFSK_TYPE_FILE);
    CHECK(nfsk_link(v, hard, NFSK_ROOT_INO, "OtherHardLink", &error) == 0 && nfsk_open_item(v, hard) == 0 &&
          nfsk_remove(v, NFSK_ROOT_INO, "OpenHardLink") == 0 && nfsk_getattr(v, hard, &a) == 0 && a.nlink == 1,
          "removing a nonfinal hard link does not add a retention link");
    CHECK(nfsk_remove(v, NFSK_ROOT_INO, "OtherHardLink") == 0 && nfsk_getattr(v, hard, &a) == 0 && a.nlink == 0 &&
          nfsk_close_item(v, hard) == 0, "last hard link is retained until final close");
    uint64_t empty = create(v, NFSK_ROOT_INO, "OpenEmptyDirectory", NFSK_TYPE_DIR);
    CHECK(nfsk_open_item(v, empty) == 0 && nfsk_remove(v, NFSK_ROOT_INO, "OpenEmptyDirectory") == 0 &&
          nfsk_getattr(v, empty, &a) == 0 && a.type == NFSK_TYPE_DIR && a.nlink == 0,
          "an open empty directory retains its inode until close");
    CHECK(!nfsk_create(v, empty, "Child", NFSK_TYPE_FILE, &error) && error == ENOENT &&
          !nfsk_symlink(v, empty, "Link", "target", &error) && error == ENOENT &&
          nfsk_link(v, source, empty, "Link", &error) == -1 && error == ENOENT &&
          nfsk_close_item(v, empty) == 0, "unlinked directories cannot receive new children");

    uint64_t retry = create(v, NFSK_ROOT_INO, "RetryCleanup", NFSK_TYPE_FILE);
    require(nfsk_open_item(v, retry) == 0 && nfsk_remove(v, NFSK_ROOT_INO, "RetryCleanup") == 0, "cleanup retry fixture");
    d.fail_reads = 1;
    CHECK(nfsk_close_item(v, retry) == -EIO, "failed final close reports its I/O error");
    d.fail_reads = 0;
    CHECK(nfsk_sync(v) == 0 && nfsk_getattr(v, retry, &a) == -ENOENT, "synchronize retries pending retention cleanup");
    check_retention_lifetime(v, &d);

    uint64_t meta = create(v, NFSK_ROOT_INO, "Metadata", NFSK_TYPE_FILE);
    nfsk_metadata_t metadata = { .valid = NFSK_SET_BTIME | NFSK_SET_MTIME | NFSK_SET_ATIME | NFSK_SET_FLAGS,
        .btime_sec = 946684800, .btime_nsec = 123456700, .mtime_sec = 946684801,
        .atime_sec = 946684802, .flags = UF_IMMUTABLE };
    CHECK(nfsk_set_metadata(v, meta, &metadata) == 0 && nfsk_getattr(v, meta, &a) == 0 &&
          a.btime_sec == 946684800 && a.btime_nsec == 123456700 && a.mtime_sec == 946684801 &&
          a.atime_sec == 946684802 && a.flags == UF_IMMUTABLE && a.mode == 0666,
          "locking a regular file preserves synthesized permissions and explicit timestamps");
    metadata.btime_nsec = 1000000000;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == -EINVAL, "invalid nanoseconds are rejected");
    metadata.btime_nsec = 0; metadata.btime_sec = INT64_MAX;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == -EINVAL, "NTFS timestamp overflow is rejected");
    metadata.btime_sec = 946684800; metadata.flags = UF_HIDDEN;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == -ENOTSUP && nfsk_getattr(v, meta, &a) == 0 && a.flags == UF_IMMUTABLE,
          "unsupported BSD flags fail without changing existing metadata");
    metadata.valid = NFSK_SET_FLAGS; metadata.flags = 0;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == 0 && nfsk_getattr(v, meta, &a) == 0 && a.flags == 0 &&
          a.mode == 0666, "unlocking keeps the default mode");
    CHECK(nfsk_write(v, meta, 0, "x", 1, &error) == 1 && nfsk_getattr(v, meta, &a) == 0 && a.btime_sec == 946684800,
          "ordinary writes do not replace creation time with ctime");

    nfsk_metadata_t mode = { .valid = NFSK_SET_MODE, .mode = 0600 };
    uint64_t default_file = create(v, NFSK_ROOT_INO, "DefaultFile", NFSK_TYPE_FILE);
    uint64_t default_dir = create(v, NFSK_ROOT_INO, "DefaultFolder", NFSK_TYPE_DIR);
    CHECK(!nfsk_set_metadata(v, default_file, &mode) && !nfsk_getattr(v, default_file, &a) &&
          !a.has_mode_ea && a.mode == 0666, "non-executable file stays at its default without an EA");
    mode.mode = 0755;
    CHECK(!nfsk_set_metadata(v, default_dir, &mode) && !nfsk_getattr(v, default_dir, &a) &&
          !a.has_mode_ea && a.mode == 0777, "directory search bits never create an EA");
    uint64_t other = lookup(v, NFSK_ROOT_INO, "OtherEA");
    CHECK(!nfsk_getattr(v, other, &a) && !a.has_mode_ea && a.mode == 0666 &&
          !nfsk_set_metadata(v, other, &mode) && !nfsk_getattr(v, other, &a) &&
          a.has_mode_ea && a.mode == 0755, "append $LXMOD alongside unrelated EAs");
    uint64_t linux_file = lookup(v, NFSK_ROOT_INO, "LinuxFile");
    uint64_t linux_dir = lookup(v, NFSK_ROOT_INO, "LinuxFolder");
    uint64_t large = lookup(v, NFSK_ROOT_INO, "LargeEA");
    CHECK(!nfsk_set_metadata(v, large, &mode) && !nfsk_getattr(v, large, &a) &&
          a.has_mode_ea && a.mode == 0755, "append mode after a nonresident vendor EA");
    mode.mode = 0640;
    CHECK(!nfsk_set_metadata(v, large, &mode) && !nfsk_getattr(v, large, &a) &&
          a.has_mode_ea && a.mode == 0640, "update the mode within a nonresident EA list");
    mode.mode = 0600;
    CHECK(!nfsk_getattr(v, linux_file, &a) && a.has_mode_ea && a.mode == 0751 &&
          !nfsk_set_metadata(v, linux_file, &mode) && !nfsk_getattr(v, linux_file, &a) &&
          a.has_mode_ea && a.mode == 0600, "Linux file ignores privileged bits and retains a non-executable mode");
    mode.mode = 0701;
    CHECK(!nfsk_getattr(v, linux_dir, &a) && a.has_mode_ea && a.mode == 0750 &&
          !nfsk_set_metadata(v, linux_dir, &mode) && !nfsk_getattr(v, linux_dir, &a) &&
          a.mode == 0701, "an existing directory mode is writable");
    uint64_t foreign = lookup(v, NFSK_ROOT_INO, "ForeignMode");
    uint64_t duplicate = lookup(v, NFSK_ROOT_INO, "DuplicateMode");
    uint64_t malformed = lookup(v, NFSK_ROOT_INO, "MalformedEA");
    CHECK(!nfsk_getattr(v, malformed, &a) && a.mode == 0666 && !a.has_mode_ea &&
          nfsk_set_metadata(v, malformed, &mode) == -EEXIST, "malformed tail invalidates the entire mode record");
    CHECK(foreign && nfsk_getattr(v, foreign, &a) == 0 && a.mode == 0666 && !a.has_mode_ea &&
          nfsk_set_metadata(v, foreign, &mode) == -EEXIST && !nfsk_getattr(v, duplicate, &a) &&
          a.mode == 0666 && nfsk_set_metadata(v, duplicate, &mode) == -EEXIST,
          "duplicate and mismatched native modes cannot grant execution or be overwritten");
    CHECK(nfsk_write(v, foreign, 0, "keep", 4, &error) == 4 &&
          nfsk_truncate_for_setattr(v, foreign, 0, &mode) == -EEXIST && has_payload(v, foreign, "keep"),
          "conflicting mode rejects combined mode and size before truncating the file");
    mode.mode = 0100;
    CHECK(nfsk_set_metadata(v, meta, &mode) == 0 && nfsk_getattr(v, meta, &a) == 0 &&
          a.mode == 0100 && a.has_mode_ea && a.flags == 0 && has_payload(v, meta, "x"),
          "first execute bit creates only the requested permissions");
    CHECK(nfsk_listxattr(v, meta, NULL, 0) == 0 &&
          nfsk_getxattr(v, meta, "$LXMOD", NULL, 0) == -EPERM &&
          nfsk_setxattr(v, meta, "$LXMOD", NULL, 0, NFSK_XATTR_DELETE) == -EPERM,
          "native permissions stay separate from public stream attributes");
    mode.mode = 0400;
    CHECK(nfsk_set_metadata(v, meta, &mode) == 0 && nfsk_getattr(v, meta, &a) == 0 &&
          a.mode == 0400 && a.has_mode_ea && !a.flags, "clearing execute preserves the new read/write bits");
    mode.mode = 0010;
    CHECK(nfsk_set_metadata(v, meta, &mode) == 0 &&
          nfsk_link(v, meta, NFSK_ROOT_INO, "Alias", &error) == 0 &&
          nfsk_rename(v, NFSK_ROOT_INO, "Alias", NFSK_ROOT_INO, "RenamedAlias") == 0 &&
          nfsk_getattr(v, lookup(v, NFSK_ROOT_INO, "RenamedAlias"), &a) == 0 && a.mode == 0010,
          "native mode follows hard links and renames");
    metadata.flags = UF_IMMUTABLE;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == 0 && nfsk_getattr(v, meta, &a) == 0 &&
          a.flags == UF_IMMUTABLE && a.mode == 0010, "locking an executable keeps its mode");
    CHECK(nfsk_check_write_access(v, meta) == -EPERM &&
          nfsk_write(v, meta, 0, "y", 1, &error) == -1 && error == EPERM &&
          nfsk_truncate(v, meta, 0) == -EPERM && nfsk_preallocate(v, meta, 0, 512, false) == -EPERM &&
          nfsk_setxattr(v, meta, "test", "x", 1, NFSK_XATTR_SET) == -EPERM && has_payload(v, meta, "x"),
          "uchg blocks writable opens and data, allocation and xattr changes");
    CHECK(nfsk_remove(v, NFSK_ROOT_INO, "RenamedAlias") == -EPERM &&
          nfsk_rename(v, NFSK_ROOT_INO, "Metadata", NFSK_ROOT_INO, "Moved") == -EPERM &&
          nfsk_rename(v, NFSK_ROOT_INO, "ForeignMode", NFSK_ROOT_INO, "Metadata") == -EPERM &&
          lookup(v, NFSK_ROOT_INO, "Metadata") == meta && lookup(v, NFSK_ROOT_INO, "ForeignMode") == foreign,
          "uchg blocks removal, moving and overwriting before namespace mutation");
    metadata.flags = 0;
    CHECK(nfsk_set_metadata(v, meta, &metadata) == 0 && nfsk_getattr(v, meta, &a) == 0 &&
          a.mode == 0010 && !a.flags && nfsk_check_write_access(v, meta) == 0,
          "unlock restores write access without changing permissions");
    require(nfsk_sync(v) == 0, "sync before flag observer");
    for (int directory = 0; directory < 2; directory++) {
        const char *name = directory ? "PreservedFlagsDirectory" : "PreservedFlagsFile";
        uint64_t preserved = lookup(v, NFSK_ROOT_INO, name);
        uint32_t before = read_native_flags(argv[1], name);
        CHECK((before & le32_to_cpu(FILE_ATTR_HIDDEN)) && nfsk_getattr(v, preserved, &a) == 0 &&
              a.flags == (directory ? 0 : UF_IMMUTABLE) && a.mode == (directory ? 0777 : 0666),
              "Windows HIDDEN stays invisible to macOS flags and only files inherit a lock");
        metadata.flags = 0;
        CHECK(nfsk_set_metadata(v, preserved, &metadata) == 0 && nfsk_sync(v) == 0 &&
              read_native_flags(argv[1], name) == (directory ? before : before & ~le32_to_cpu(FILE_ATTR_READONLY)),
              "unlock changes only the native file READONLY bit and preserves all folder attributes");
        metadata.flags = UF_IMMUTABLE;
        CHECK(nfsk_set_metadata(v, preserved, &metadata) == (directory ? -ENOTSUP : 0) &&
              nfsk_sync(v) == 0 && read_native_flags(argv[1], name) == before,
              "locking restores native READONLY without changing hidden/offline/archive/index/compression bits");
    }

    char target[4096];
    uint64_t interix = lookup(v, NFSK_ROOT_INO, "InterixLink");
    CHECK(interix && nfsk_getattr(v, interix, &a) == 0 && a.type == NFSK_TYPE_SYMLINK &&
          nfsk_readlink(v, interix, target, sizeof target) == 0 && !strcmp(target, "Metadata"), "existing Interix symlinks have consistent type and target");
    nfsk_metadata_t interix_flags = { .valid = NFSK_SET_MODE, .mode = 0755 };
    CHECK(nfsk_set_metadata(v, interix, &interix_flags) == -ENOTSUP &&
          nfsk_getattr(v, interix, &a) == 0 && a.type == NFSK_TYPE_SYMLINK &&
          nfsk_readlink(v, interix, target, sizeof target) == 0 && !strcmp(target, "Metadata"),
          "regular-file modes do not affect Interix symlinks");
    uint64_t relative = nfsk_symlink(v, NFSK_ROOT_INO, "RelativeLink", "Metadata", &error);
    uint64_t absolute = nfsk_symlink(v, NFSK_ROOT_INO, "AbsoluteLink", "/some/absolute/path", &error);
    CHECK(relative && nfsk_getattr(v, relative, &a) == 0 && a.type == NFSK_TYPE_SYMLINK &&
          nfsk_readlink(v, relative, target, sizeof target) == 0 && !strcmp(target, "Metadata"), "relative symlink creation and readback agree");
    CHECK(absolute && nfsk_readlink(v, absolute, target, sizeof target) == 0 && !strcmp(target, "/some/absolute/path"), "absolute POSIX symlink target is preserved");
    uint64_t link_parent = create(v, NFSK_ROOT_INO, "SmallLinkDirectory", NFSK_TYPE_DIR);
    uint64_t nested = nfsk_symlink(v, link_parent, "Link", "../Metadata", &error);
    CHECK(nested && nfsk_readlink(v, nested, target, sizeof target) == 0 && !strcmp(target, "../Metadata"),
          "symlinks can be created in a resident directory index");
    CHECK(!nfsk_symlink(v, NFSK_ROOT_INO, "relativelink", "other", &error) && error == EEXIST, "symlink creation rejects case-folded duplicates");
    char oversized_target[4097]; memset(oversized_target, 'x', sizeof oversized_target - 1); oversized_target[4096] = 0;
    CHECK(!nfsk_symlink(v, NFSK_ROOT_INO, "TooLongLink", oversized_target, &error) && error == ENAMETOOLONG &&
          !lookup(v, NFSK_ROOT_INO, "TooLongLink"), "oversized symlink target is rejected before namespace mutation");
    CHECK(!nfsk_create(v, NFSK_ROOT_INO, "NotAFifo", NFSK_TYPE_FIFO, &error) && error == ENOTSUP,
          "unsupported special-file creation is not converted into an ordinary file");

    uint64_t allocation = create(v, NFSK_ROOT_INO, "Allocation", NFSK_TYPE_FILE);
    require(nfsk_write(v, allocation, 0, "payload", 7, &error) == 7, "allocation payload");
    CHECK(nfsk_preallocate(v, allocation, 777, 65536, true) >= 65536 && nfsk_getattr(v, allocation, &a) == 0 &&
          a.size == 7 && a.alloc_size >= 65536 && has_payload(v, allocation, "payload"), "preallocation reserves space without changing EOF or payload");
    CHECK(nfsk_preallocate(v, allocation, 0, 32768, false) == 0, "already reserved range needs no new allocation");
    uint64_t before_allocation = a.alloc_size;
    CHECK(nfsk_preallocate(v, allocation, 0, 1LL << 40, true) == -ENOSPC && nfsk_getattr(v, allocation, &a) == 0 &&
          a.size == 7 && a.alloc_size == before_allocation, "ENOSPC leaves original allocation and EOF intact");
    CHECK(nfsk_preallocate(v, allocation, 0, INT64_MAX, true) == -EFBIG, "allocation range overflow is rejected");
    uint64_t keep = create(v, NFSK_ROOT_INO, "KeepEOF", NFSK_TYPE_FILE);
    require(nfsk_write(v, keep, 0, "payload", 7, &error) == 7 && nfsk_preallocate(v, keep, 0, 65536, true) >= 65536,
            "reservation with unchanged EOF fixture");
    CHECK(nfsk_truncate(v, allocation, 65536) == 0, "logical EOF can grow into reserved storage");
    char zeroes[512]; memset(zeroes, 1, sizeof zeroes);
    CHECK(nfsk_read(v, allocation, 4096, zeroes, sizeof zeroes, &error) == sizeof zeroes &&
          !memcmp(zeroes, (char[512]){0}, sizeof zeroes), "reserved uninitialized storage reads as zero, never old disk contents");

    uint64_t sparse = create(v, NFSK_ROOT_INO, "Sparse", NFSK_TYPE_FILE);
    require(nfsk_truncate(v, sparse, 3 * 1024 * 1024) == 0 && nfsk_write(v, sparse, 1024 * 1024, "data", 4, &error) == 4, "sparse fixture");
    int64_t offset = -1;
    CHECK(nfsk_seek_region(v, sparse, 0, true, &offset) == 0 && offset == 1024 * 1024, "SEEK_DATA skips the leading sparse hole");
    CHECK(nfsk_seek_region(v, sparse, 0, false, &offset) == 0 && offset == 0, "SEEK_HOLE returns the current hole offset");
    CHECK(nfsk_seek_region(v, sparse, 1024 * 1024 + 1, true, &offset) == 0 && offset == 1024 * 1024 + 1, "SEEK_DATA preserves an offset already in data");
    CHECK(nfsk_seek_region(v, sparse, 1024 * 1024, false, &offset) == 0 && offset == 1024 * 1024 + 4096, "SEEK_HOLE finds the next actual runlist hole");
    CHECK(nfsk_seek_region(v, sparse, 2 * 1024 * 1024, true, &offset) == -ENXIO &&
          nfsk_seek_region(v, sparse, 3 * 1024 * 1024, false, &offset) == -ENXIO, "missing data and EOF return ENXIO");
    CHECK(nfsk_seek_region(v, sparse, -1, true, &offset) == -EINVAL, "negative seek is rejected");
    CHECK(nfsk_getattr(v, sparse, &a) == 0 && a.alloc_size < a.size, "sparse allocation reports physical rather than logical storage");
    CHECK(nfsk_preallocate(v, sparse, 0, 4096, true) == -ENOTSUP, "unsupported sparse preallocation is rejected");

    nfsk_statfs_t before, after;
    require(nfsk_statfs(v, &before) == 0, "original volume identity");
    CHECK(nfsk_rename_volume(v, "Renamed NTFS") == 0 && nfsk_statfs(v, &after) == 0 &&
          !strcmp(after.volume_name, "Renamed NTFS") && before.volume_serial == after.volume_serial, "volume rename preserves persistent identity");
    char unicode_label[382];
    for (int i = 0; i < 127; i++) memcpy(unicode_label + i * 3, "\xe6\xb5\x8b", 3);
    unicode_label[381] = 0;
    CHECK(nfsk_rename_volume(v, unicode_label) == 0 && nfsk_statfs(v, &after) == 0 && !strcmp(after.volume_name, unicode_label),
          "maximum-length Unicode volume label is not truncated in statistics");
    require(nfsk_rename_volume(v, "Renamed NTFS") == 0, "restore test label");
    CHECK(nfsk_rename_volume(v, "bad/name") == -EINVAL && nfsk_rename_volume(v, "") == -EINVAL, "invalid volume labels are rejected");
    char long_name[130]; memset(long_name, 'x', 128); long_name[128] = 0;
    CHECK(nfsk_rename_volume(v, long_name) == -ENAMETOOLONG, "oversized volume label is rejected");
    CHECK(nfsk_set_metadata(v, 3, &metadata) == -EPERM && nfsk_preallocate(v, 3, 0, 1, false) == -EPERM &&
          nfsk_seek_region(v, 3, 0, true, &offset) == -EPERM && nfsk_open_item(v, 3) == -EPERM, "new bridge operations protect reserved metadata");
    nfsk_umount(v);
    ntfs_volume *observer = ntfs_mount(argv[1], NTFS_MNT_RDONLY | NTFS_MNT_FORENSIC);
    require(observer != NULL, "open mode observer");
    native_modes(observer, NULL);
    require(!ntfs_umount(observer, FALSE), "close mode observer");
    v = nfsk_mount(&d, true, &error);
    require(v != NULL, "read-only remount");
    CHECK(nfsk_getattr(v, NFSK_ROOT_INO, &a) == 0 && a.flags == 0, "root stays visible after read-only remount");
    root_metadata.valid = NFSK_SET_FLAGS; root_metadata.flags = 0;
    CHECK(nfsk_set_metadata(v, NFSK_ROOT_INO, &root_metadata) == -EROFS,
          "root flag requests still respect read-only mode");
    CHECK(nfsk_statfs(v, &after) == 0 && !strcmp(after.volume_name, "Renamed NTFS"), "volume label survives remount");
    CHECK(nfsk_getattr(v, meta, &a) == 0 && a.btime_sec == 946684800 && a.flags == 0 && a.mode == 0010 &&
          has_payload(v, meta, "x") && nfsk_set_metadata(v, meta, &mode) == -EROFS,
          "executable mode, content and timestamps survive read-only remount");
    CHECK(nfsk_getattr(v, lookup(v, NFSK_ROOT_INO, "PreservedFlagsFile"), &a) == 0 &&
          a.flags == UF_IMMUTABLE && a.mode == 0666, "Windows lock survives remount independently of mode");
    CHECK(nfsk_getattr(v, allocation, &a) == 0 && a.size == 65536 && a.alloc_size >= 65536, "preallocation survives close and remount");
    CHECK(nfsk_getattr(v, keep, &a) == 0 && a.size == 7 && a.alloc_size >= 65536 && has_payload(v, keep, "payload"),
          "reservation and unchanged small EOF both survive remount");
    CHECK(nfsk_readlink(v, absolute, target, sizeof target) == 0 && !strcmp(target, "/some/absolute/path"), "symlink survives read-only remount");
    CHECK(nfsk_rename_volume(v, "No") == -EROFS && nfsk_set_metadata(v, meta, &metadata) == -EROFS &&
          nfsk_preallocate(v, allocation, 0, 1, true) == -EROFS &&
          !nfsk_symlink(v, NFSK_ROOT_INO, "NoLink", "target", &error) && error == EROFS, "all new mutations respect read-only mode");
    anchors = 0;
    CHECK(nfsk_readdir(v, NFSK_ROOT_INO, 0, &anchors, retained_names) == 0 && anchors == 0, "normal close/unmount leaves no retention links on disk");
    nfsk_umount(v);
    check_retention_teardown(&d, argv[1]);
    check_cases(&d, argv[1]);
    close(d.fd);
    printf("%d feature checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
