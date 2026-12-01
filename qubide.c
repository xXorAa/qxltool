/*
 * QubIDE image access, based on the QUBIDE/QL-SD tool by Graeme Gregory
 * (2014), itself based in part on qltools by Giuseppe Zanetti (1992).
 * Disk layout follows qubide-source/windev_in and Part/change_asm.
 */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#endif

#include "qubide.h"
#include "q40card.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

enum {
    SECTOR = 512, FAT_OFFSET = 0x100, DIR_SIZE = 64, MAX_NAME = 36,
    DIRECTORY = 255, QDOS_EPOCH = 283996800, MAX_FILE = 0xfefd, PARTITIONS = 32
};

struct image {
    FILE *fp;
    uint64_t base;
    int swapped, writable, write_failed;
    unsigned slot, block_size, mapping, total;
    unsigned char disk_header[SECTOR], header[SECTOR];
    unsigned char *fat;
};

struct entry {
    uint32_t length, data;
    unsigned number, type;
    char name[MAX_NAME + 1];
};

struct chain {
    unsigned *blocks;
    size_t count;
};

static unsigned word(const unsigned char *p)
{
    return ((unsigned)p[0] << 8) | p[1];
}

static uint32_t longword(const unsigned char *p)
{
    return ((uint32_t)word(p) << 16) | word(p + 2);
}

static void put_word(unsigned char *p, unsigned value)
{
    p[0] = value >> 8;
    p[1] = value;
}

static void put_longword(unsigned char *p, uint32_t value)
{
    put_word(p, value >> 16);
    put_word(p + 2, value);
}

static int read_image(struct image *disk, uint64_t offset, void *buf, size_t len)
{
    off_t pos = disk->base + offset;

    if (pos < 0 || (uint64_t)pos != disk->base + offset ||
        fseeko(disk->fp, pos, SEEK_SET) || fread(buf, 1, len, disk->fp) != len)
        return -1;
    if (disk->swapped)
        swab16buf(buf, len);
    return 0;
}

static unsigned partition_offset(unsigned slot)
{
    return 0x30 + 4 * (slot - 1) + (slot > 8 ? 0x10 : 0);
}

static int lock_image(FILE *fp)
{
#ifdef F_SETLK
    struct flock lock = {0};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(fileno(fp), F_SETLK, &lock) < 0) {
        perror("Cannot lock QubIDE image for writing");
        return -1;
    }
#else
    (void)fp;
#endif
    return 0;
}

static int open_image(struct image *disk, const char *path)
{
    const char *suffix = strrchr(path, '#');
    unsigned sectors_per_cylinder;

    disk->slot = 1;
    if (suffix) {
        char *end;
        unsigned long slot = strtoul(suffix + 1, &end, 10);
        if (suffix == path || !isdigit((unsigned char)suffix[1]) ||
            *end || slot < 1 || slot > PARTITIONS) {
            fputs("QubIDE partition must be in the range 1–32\n", stderr);
            return -1;
        }
        char *name = malloc(suffix - path + 1);
        if (!name)
            return -1;
        memcpy(name, path, suffix - path);
        name[suffix - path] = '\0';
        disk->fp = fopen(name, disk->writable ? "r+b" : "rb");
        free(name);
        disk->slot = slot;
    } else {
        disk->fp = fopen(path, disk->writable ? "r+b" : "rb");
    }
    if (!disk->fp) {
        perror(path);
        return -1;
    }

    if (disk->writable && setvbuf(disk->fp, NULL, _IONBF, 0)) {
        fputs("Cannot configure QubIDE image for writing\n", stderr);
        return -1;
    }
    if (disk->writable && lock_image(disk->fp))
        return -1;

    if (read_image(disk, 0, disk->disk_header, SECTOR))
        goto invalid;
    disk->swapped = !memcmp(disk->disk_header, "LQ1W", 4);
    if (disk->swapped && read_image(disk, 0, disk->disk_header, SECTOR))
        goto invalid;
    if (memcmp(disk->disk_header, "QLW1", 4))
        goto invalid;

    const unsigned char *part = disk->disk_header + partition_offset(disk->slot);
    sectors_per_cylinder = word(disk->disk_header + 0x1c);
    if (!word(part) || (word(part + 2) && !sectors_per_cylinder)) {
        fprintf(stderr, "QubIDE partition %u is unavailable\n", disk->slot);
        return -1;
    }
    disk->base = (uint64_t)word(part + 2) * sectors_per_cylinder * SECTOR;
    if (read_image(disk, 0, disk->header, SECTOR) ||
        memcmp(disk->header, "QLW1", 4))
        goto invalid;

    disk->block_size = word(disk->header + 0x20) * SECTOR;
    disk->total = word(disk->header + 0x18);
    /* Each partition has its own local FAT size in the first table entry. */
    disk->mapping = word(disk->header + 0x30);
    size_t fat_bytes = (size_t)disk->total * 4;
    if (!disk->total || !disk->block_size || !disk->mapping || disk->mapping >= disk->total ||
        FAT_OFFSET + fat_bytes > (uint64_t)disk->mapping * disk->block_size)
        goto invalid;

    disk->fat = malloc(fat_bytes);
    if (!disk->fat || read_image(disk, FAT_OFFSET, disk->fat, fat_bytes))
        goto invalid;
    return 0;

invalid:
    fputs("Invalid or truncated QubIDE image or allocation map\n", stderr);
    return -1;
}

static int file_chain(const struct image *disk, const struct entry *file,
                      struct chain *chain)
{
    size_t found = 0;

    if (file->length < DIR_SIZE || file->number > MAX_FILE)
        return -1;
    chain->count = ((uint64_t)file->length + disk->block_size - 1) / disk->block_size;
    if (chain->count > disk->total)
        return -1;
    chain->blocks = calloc(chain->count, sizeof(*chain->blocks));
    if (!chain->blocks)
        return -1;
    for (unsigned i = 0; i < disk->total; i++) {
        const unsigned char *record = disk->fat + 4 * i;
        unsigned logical = word(record + 2);
        if (word(record) != file->number || logical >= chain->count)
            continue;
        if (i < disk->mapping)
            break;
        /* getlblk in the QubIDE driver takes the first matching FAT record. */
        if (chain->blocks[logical])
            continue;
        chain->blocks[logical] = i;
        found++;
    }
    if (found == chain->count)
        return 0;
    free(chain->blocks);
    chain->blocks = NULL;
    return -1;
}

static void decode_entry(struct entry *entry, const unsigned char *bytes)
{
    unsigned len = word(bytes + 0x0e);

    memset(entry, 0, sizeof(*entry));
    if (len > MAX_NAME)
        return;
    entry->length = longword(bytes);
    entry->data = longword(bytes + 6);
    entry->type = bytes[5];
    entry->number = word(bytes + 0x3a);
    memcpy(entry->name, bytes + 0x10, len);
}

static int read_root(struct image *disk, struct entry *root)
{
    unsigned char bytes[DIR_SIZE];
    for (unsigned i = disk->mapping; i < disk->total; i++) {
        if (longword(disk->fat + 4 * i) != 0)
            continue;
        if (read_image(disk, (uint64_t)i * disk->block_size, bytes, sizeof(bytes)))
            break;
        decode_entry(root, bytes);
        if (root->number == 0 && !root->name[0] && root->type == DIRECTORY &&
            root->length >= DIR_SIZE && root->length % DIR_SIZE == 0)
            return 0;
        break;
    }
    fputs("Invalid QubIDE root directory\n", stderr);
    return -1;
}

static int name_equal(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    }
    return 1;
}

static uint64_t chain_offset(const struct image *disk, const struct chain *chain,
                             uint32_t position)
{
    return (uint64_t)chain->blocks[position / disk->block_size] * disk->block_size +
           position % disk->block_size;
}

static unsigned first_fat_block(const struct image *disk, unsigned number, unsigned logical)
{
    uint32_t record = ((uint32_t)number << 16) | logical;
    for (unsigned i = disk->mapping; i < disk->total; i++) {
        if (longword(disk->fat + 4 * i) == record)
            return i;
    }
    return disk->total;
}

static int directory_chain(struct image *disk, const struct entry *dir,
                           struct chain *chain, unsigned char *header)
{
    struct entry actual = *dir;
    unsigned block = first_fat_block(disk, dir->number, 0);

    /* makedir_asm stores the current length in the directory's own header. */
    if (block == disk->total ||
        read_image(disk, (uint64_t)block * disk->block_size, header, DIR_SIZE) ||
        header[5] != DIRECTORY)
        return -1;
    actual.length = longword(header);
    if (actual.length % DIR_SIZE)
        return -1;
    return file_chain(disk, &actual, chain);
}

enum { DIRECTORY_UNREADABLE = -2 };

/* QubIDE directory entries store full QDOS names, including the parent prefix. */
static int walk_directory(struct image *disk, const struct entry *dir,
                          const char *target, struct entry *match, struct entry *parent,
                          int recursive,
                          FILE *out, int short_list)
{
    struct chain chain;
    unsigned char header[DIR_SIZE];
    size_t prefix = strlen(dir->name);
    int result = 0;

    if (directory_chain(disk, dir, &chain, header))
        return DIRECTORY_UNREADABLE;
    for (uint32_t pos = DIR_SIZE; pos < longword(header); pos += DIR_SIZE) {
        unsigned char bytes[DIR_SIZE];
        struct entry item;
        uint64_t offset = chain_offset(disk, &chain, pos);

        if (read_image(disk, offset, bytes, sizeof(bytes))) {
            result = -1;
            break;
        }
        decode_entry(&item, bytes);
        size_t len = strlen(item.name);
        if (item.length < DIR_SIZE || !item.number || item.number > MAX_FILE ||
            len <= prefix || (prefix && (item.name[prefix] != '_' ||
            len == prefix + 1 || !name_equal(item.name, dir->name, prefix))))
            continue;
        if (target && strlen(target) == len && name_equal(item.name, target, len)) {
            *match = item;
            if (parent)
                *parent = *dir;
            result = 1;
            break;
        }
        if (out) {
            const char *name = recursive ? item.name : item.name + (prefix ? prefix + 1 : 0);
            int printed;
            if (short_list)
                printed = fprintf(out, "%s\n", name);
            else if (item.type == DIRECTORY)
                printed = fprintf(out, "%-36s (dir)", name);
            else
                printed = fprintf(out, "%-36s %8" PRIu32, name, item.length - DIR_SIZE);
            if (!short_list && printed >= 0 && item.type == 1)
                printed = fprintf(out, " (executable, data space %" PRIu32 ")", item.data);
            if (!short_list && printed >= 0)
                printed = fputc('\n', out);
            if (printed < 0) {
                result = -1;
                break;
            }
        }
        if (item.type == DIRECTORY && (recursive ||
            (target && strlen(target) > len && target[len] == '_' &&
             name_equal(item.name, target, len)))) {
            if (parent)
                *parent = item;
            result = walk_directory(disk, &item, target, match, parent, recursive, out, short_list);
            if (recursive && result == DIRECTORY_UNREADABLE) {
                fprintf(stderr, "Skipping unreadable QubIDE directory: %s\n", item.name);
                result = 0;
            }
            if ((target && parent) || result)
                break;
        }
    }
    free(chain.blocks);
    return result;
}

static int copy_file(struct image *disk, const struct entry *file, FILE *out)
{
    struct chain chain;
    unsigned char bytes[8192];
    int result = 0;

    if (file_chain(disk, file, &chain))
        return -1;
    for (uint64_t pos = DIR_SIZE; pos < file->length;) {
        unsigned within = pos % disk->block_size;
        size_t len = disk->block_size - within;
        if (len > sizeof(bytes))
            len = sizeof(bytes);
        if (len > file->length - pos)
            len = file->length - pos;
        uint64_t offset = (uint64_t)chain.blocks[pos / disk->block_size] *
                          disk->block_size + within;
        /* Read the last word in full even when the payload length is odd. */
        if (read_image(disk, offset, bytes, len + (disk->swapped && (len & 1))) ||
            fwrite(bytes, 1, len, out) != len) {
            result = -1;
            break;
        }
        pos += len;
    }
    free(chain.blocks);
    return result;
}

static int write_image(struct image *disk, uint64_t offset, unsigned char *buf, size_t len)
{
    off_t pos = disk->base + offset;
    if (pos < 0 || (uint64_t)pos != disk->base + offset ||
        fseeko(disk->fp, pos, SEEK_SET))
        return -1;

    if (disk->swapped)
        swab16buf(buf, len);
    size_t written = fwrite(buf, 1, len, disk->fp);
    if (disk->swapped)
        swab16buf(buf, len);
    return written == len && !fflush(disk->fp) ? 0 : -1;
}

static int sync_image(struct image *disk)
{
#ifdef _WIN32
    return _commit(fileno(disk->fp));
#else
    return fsync(fileno(disk->fp));
#endif
}

int qxqub_format(const char *path, const char *size, char *const *labels, int force)
{
    enum { MAX_MIB = 256, HEADS = 16, TRACK_SECTORS = 32, LABEL_SIZE = 10 };
    const unsigned cylinder_sectors = HEADS * TRACK_SECTORS;
    const char *error = "Cannot format QubIDE image";
    char *end;
    unsigned long mib = strtoul(size, &end, 10);
    struct image disk = {.swapped = 1};
    unsigned char empty_dir[DIR_SIZE] = {0};
    struct stat st;
    int result = -1;

    if (!isdigit((unsigned char)size[0]) || *end || mib < 1 || mib > MAX_MIB) {
        fprintf(stderr, "QubIDE size must be an integer from 1 to %d MiB\n", MAX_MIB);
        return -1;
    }
    if (!*path || strchr(path, '#') || !labels[0] || !*labels[0]) {
        fputs("QubIDE creation requires an image path and a volume label\n", stderr);
        return -1;
    }

    unsigned sectors = mib * (1024 * 1024 / SECTOR);
    unsigned spb = 1;
    while (sectors / spb > UINT16_MAX)
        spb *= 2;
    disk.total = sectors / spb;
    disk.block_size = spb * SECTOR;

    size_t map_bytes = FAT_OFFSET + 4 * disk.total;
    disk.mapping = (map_bytes + disk.block_size - 1) / disk.block_size;
    unsigned char *map = calloc(1, map_bytes);
    if (!map) {
        perror("QubIDE allocation map");
        return -1;
    }
    memcpy(map, "QLW1", 4);
    memset(map + 4, ' ', LABEL_SIZE);
    size_t remaining = LABEL_SIZE;
    for (size_t i = 0; labels[i] && remaining; i++) {
        if (i)
            remaining--;
        size_t len = strlen(labels[i]);
        if (len > remaining)
            len = remaining;
        memcpy(map + 4 + LABEL_SIZE - remaining, labels[i], len);
        remaining -= len;
    }
    put_word(map + 0x0e, 0xa55a);
    put_word(map + 0x14, disk.total - disk.mapping - 2);
    put_word(map + 0x16, disk.total);
    put_word(map + 0x18, disk.total);
    put_word(map + 0x1a, TRACK_SECTORS);
    put_word(map + 0x1c, cylinder_sectors);
    put_word(map + 0x1e, sectors / cylinder_sectors);
    put_word(map + 0x20, spb);
    put_word(map + 0x22, disk.mapping);
    map[0x2a] = HEADS;
    map[0x2b] = PARTITIONS;
    put_word(map + partition_offset(1), disk.mapping);
    put_word(map + 0x5a, sectors / cylinder_sectors);

    unsigned char *fat = map + FAT_OFFSET;
    memset(fat, 0xff, 4 * disk.total);
    for (unsigned i = 0; i < disk.mapping; i++) {
        put_word(fat + 4 * i, 0xfeff);
        put_word(fat + 4 * i + 2, i);
    }
    put_longword(fat + 4 * disk.mapping, 0);
    put_longword(fat + 4 * (disk.mapping + 1), 0x00010000);
    /* format_asm initializes both the root and trashcan with this header. */
    put_longword(empty_dir, DIR_SIZE);
    empty_dir[5] = DIRECTORY;

    int fd = open(path, O_RDWR | O_BINARY | O_CREAT | O_EXCL, 0666);
    int created = fd >= 0;
    if (fd < 0 && force && errno == EEXIST) {
        int flags = O_RDWR | O_BINARY;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        fd = open(path, flags);
    }
    if (fd < 0) {
        perror(path);
        goto done;
    }
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "%s: QubIDE creation requires a regular image file\n", path);
        close(fd);
        goto done;
    }
    disk.fp = fdopen(fd, "r+b");
    if (!disk.fp) {
        perror(path);
        close(fd);
        goto done;
    }
    if (lock_image(disk.fp))
        goto done;
    if ((!created && ftruncate(fd, 0)) || ftruncate(fd, (off_t)sectors * SECTOR) ||
        write_image(&disk, (uint64_t)disk.mapping * disk.block_size, empty_dir, DIR_SIZE) ||
        write_image(&disk, (uint64_t)(disk.mapping + 1) * disk.block_size, empty_dir, DIR_SIZE) ||
        write_image(&disk, 0, map, map_bytes) || sync_image(&disk)) {
        perror(error);
        goto done;
    }
    result = 0;

done:
    if (disk.fp && fclose(disk.fp) && !result) {
        perror(error);
        result = -1;
    }
    if (created && result)
        unlink(path);
    free(map);
    return result;
}

static int writable_volume(struct image *disk, const struct stat *image_stat)
{
    uint64_t end = disk->base + (uint64_t)disk->total * disk->block_size;
    unsigned cylinder = word(disk->disk_header + 0x1c);

    if (S_ISREG(image_stat->st_mode) && end > (uint64_t)image_stat->st_size)
        return -1;
    for (unsigned slot = 1; slot <= PARTITIONS; slot++) {
        const unsigned char *part = disk->disk_header + partition_offset(slot);
        uint64_t start = (uint64_t)word(part + 2) * cylinder * SECTOR;
        if (slot != disk->slot && word(part) && start >= disk->base && start < end)
            return -1;
    }
    return 0;
}

static uint32_t fat_checksum(const struct image *disk, const unsigned char *fat)
{
    uint32_t sum = 0;
    for (unsigned i = 0; i < disk->total; i++)
        sum += longword(fat + 4 * i);
    return sum;
}

static int stage_allocation(const struct image *disk, unsigned char *fat,
                            const struct entry *dir, unsigned dir_logical,
                            unsigned *extra, struct chain *file, unsigned *number)
{
    unsigned char used[MAX_FILE + 1] = {0};
    unsigned free_blocks = 0;
    size_t count = 0;

    for (unsigned i = 0; i < disk->total; i++) {
        unsigned id = word(fat + 4 * i);
        if (id <= MAX_FILE)
            used[id] = 1;
        if (fat[4 * i] == 0xff)
            free_blocks++;
    }
    if (free_blocks != word(disk->header + 0x14) ||
        ((disk->header[0xfb] & 1) && fat_checksum(disk, fat) != longword(disk->header + 0xfc)))
        return -1;

    /* balloc uses the physical block containing logical block zero as the file ID. */
    for (unsigned i = disk->mapping; i < disk->total && count < file->count; i++) {
        if (fat[4 * i] != 0xff || (!count && (i <= 1 || i > MAX_FILE || used[i])))
            continue;
        if (!count)
            *number = i;
        put_word(fat + 4 * i, *number);
        put_word(fat + 4 * i + 2, count);
        file->blocks[count++] = i;
    }
    if (count != file->count)
        return 1;
    if (extra) {
        for (unsigned i = disk->mapping; i < disk->total; i++) {
            if (fat[4 * i] != 0xff)
                continue;
            *extra = i;
            put_word(fat + 4 * i, dir->number);
            put_word(fat + 4 * i + 2, dir_logical);
            return 0;
        }
        return 1;
    }
    return 0;
}

static int write_blocks(struct image *disk, const struct chain *file, FILE *src,
                         uint32_t remaining, const unsigned char *header)
{
    unsigned char buf[8192];
    for (size_t i = 0; i < file->count; i++) {
        for (unsigned pos = 0; pos < disk->block_size;) {
            size_t len = disk->block_size - pos;
            if (len > sizeof(buf))
                len = sizeof(buf);
            size_t start = (i == 0 && pos == 0) ? DIR_SIZE : 0;
            size_t bytes = len - start;
            if (bytes > remaining)
                bytes = remaining;
            if (start)
                memcpy(buf, header, start);
            if (bytes && fread(buf + start, 1, bytes, src) != bytes)
                return -1;
            memset(buf + start + bytes, 0, len - start - bytes);
            if (write_image(disk, (uint64_t)file->blocks[i] * disk->block_size + pos, buf, len))
                return -1;
            remaining -= bytes;
            pos += len;
        }
    }
    return 0;
}

struct metadata_write {
    uint64_t offset;
    unsigned char *old, *new;
    size_t length;
};

static int write_metadata(struct image *disk, struct metadata_write *writes, size_t count)
{
    size_t attempted = 0;
    while (attempted < count) {
        struct metadata_write *w = &writes[attempted++];
        if (write_image(disk, w->offset, w->new, w->length))
            break;
        if (attempted == count && !sync_image(disk))
            return 0;
    }

    /* Restore the previous metadata following a reported I/O error. */
    while (attempted) {
        struct metadata_write *w = &writes[--attempted];
        clearerr(disk->fp);
        if (write_image(disk, w->offset, w->old, w->length))
            disk->write_failed = 1;
    }
    if (sync_image(disk))
        disk->write_failed = 1;
    if (disk->write_failed)
        fputs("QubIDE metadata recovery failed\n", stderr);
    return -1;
}

static void make_header(unsigned char *header, const char *name, uint32_t length,
                        unsigned number, uint32_t date, uint32_t data_space)
{
    size_t len = strlen(name);
    memset(header, 0, DIR_SIZE);
    put_longword(header, length);
    if (data_space) {
        header[5] = 1;
        put_longword(header + 6, data_space);
    }
    put_word(header + 0x0e, len);
    memcpy(header + 0x10, name, len);
    put_longword(header + 0x34, date);
    put_word(header + 0x38, 1);
    put_word(header + 0x3a, number);
}

static int import_file(struct image *disk, const struct entry *start,
                       const char *source, const char *name)
{
    struct entry dir = *start, match;
    struct chain directory = {0}, file = {0};
    struct stat image_stat, host_stat;
    unsigned char old_dir[DIR_SIZE], new_dir[DIR_SIZE], old_slot[DIR_SIZE], entry[DIR_SIZE];
    unsigned char *old_map = NULL, *new_map = NULL;
    struct metadata_write writes[3];
    size_t nwrites = 0;
    uint32_t pos, dir_length, data_space = 0;
    unsigned id = 0, extra = 0;
    FILE *src = NULL;
    const char *error = "QubIDE file import failed";
    int result = -1;

    if (!disk->writable) {
        fputs("QubIDE write requires -w\n", stderr);
        return -1;
    }
    if (fstat(fileno(disk->fp), &image_stat) || writable_volume(disk, &image_stat)) {
        fputs("QubIDE partition exceeds the image or overlaps another partition\n", stderr);
        return -1;
    }

    char target[MAX_NAME + 1];
    int len = start->name[0] ? snprintf(target, sizeof(target), "%s_%s", start->name, name) :
                              snprintf(target, sizeof(target), "%s", name);
    if (!*name || len < 0 || len > MAX_NAME || strpbrk(name, "/\\")) {
        fputs("Invalid QubIDE destination name\n", stderr);
        return -1;
    }
    int found = walk_directory(disk, start, target, &match, &dir, 0, NULL, 0);
    if (found < 0)
        goto done;
    if (found) {
        error = "QubIDE destination already exists";
        goto done;
    }
    size_t prefix = strlen(dir.name);
    if (prefix && (disk->header[0xfb] & 2))
        memcpy(target, dir.name, prefix);
    if (prefix && strlen(target) == prefix + 1) {
        error = "Invalid QubIDE destination name";
        goto done;
    }

    /* Avoid opening the image as a source, which would also drop its POSIX lock on close. */
    if (stat(source, &host_stat)) {
        perror(source);
        return -1;
    }
    if (!S_ISREG(host_stat.st_mode) ||
        (image_stat.st_ino && host_stat.st_dev == image_stat.st_dev &&
         host_stat.st_ino == image_stat.st_ino)) {
        error = "QubIDE import source must be a separate regular file";
        goto done;
    }
    src = fopen(source, "rb");
    if (!src) {
        perror(source);
        return -1;
    }
    if (fstat(fileno(src), &host_stat) || !S_ISREG(host_stat.st_mode))
        goto done;
    if (image_stat.st_ino && host_stat.st_dev == image_stat.st_dev &&
        host_stat.st_ino == image_stat.st_ino) {
        disk->write_failed = 1;
        error = "QubIDE import source must be a separate regular file";
        goto done;
    }
    /* The driver's file positions use a 16-bit sector number and a byte offset. */
    if (host_stat.st_size < 0 || (uint64_t)host_stat.st_size + DIR_SIZE >= (UINT64_C(1) << 16) * SECTOR) {
        error = "QubIDE import source exceeds the driver file-size limit";
        goto done;
    }
    if (host_stat.st_size >= 8) {
        unsigned char trailer[8];
        if (fseeko(src, host_stat.st_size - sizeof(trailer), SEEK_SET) ||
            fread(trailer, 1, sizeof(trailer), src) != sizeof(trailer) ||
            fseeko(src, 0, SEEK_SET))
            goto done;
        if (!memcmp(trailer, "XTcc", 4))
            data_space = longword(trailer + 4);
    }
    uint32_t length = (uint32_t)host_stat.st_size + DIR_SIZE;
    uint32_t date = (uint32_t)((int64_t)host_stat.st_mtime + QDOS_EPOCH);
    file.count = (length + disk->block_size - 1) / disk->block_size;
    if (file.count > disk->total) {
        error = "QubIDE partition has insufficient free space";
        goto done;
    }
    file.blocks = malloc(file.count * sizeof(*file.blocks));
    if (!file.blocks || directory_chain(disk, &dir, &directory, old_dir))
        goto done;
    dir_length = longword(old_dir);
    for (pos = DIR_SIZE; pos < dir_length; pos += DIR_SIZE) {
        if (read_image(disk, chain_offset(disk, &directory, pos), old_slot, DIR_SIZE))
            goto done;
        if (!word(old_slot + 0x0e))
            break;
    }
    int at_boundary = pos == dir_length && pos % disk->block_size == 0;
    if (at_boundary)
        extra = first_fat_block(disk, dir.number, directory.count);
    int grow = at_boundary && extra == disk->total;
    if (pos == dir_length && dir_length >= (UINT32_C(1) << 16) * SECTOR - DIR_SIZE) {
        error = "QubIDE directory exceeds the driver file-size limit";
        goto done;
    }

    size_t fat_bytes = disk->total * 4;
    size_t map_bytes = FAT_OFFSET + fat_bytes;
    old_map = malloc(map_bytes);
    new_map = malloc(map_bytes);
    if (!old_map || !new_map)
        goto done;
    memcpy(old_map, disk->header, FAT_OFFSET);
    memcpy(old_map + FAT_OFFSET, disk->fat, fat_bytes);
    memcpy(new_map, old_map, map_bytes);
    unsigned char *fat = new_map + FAT_OFFSET;
    int allocation = stage_allocation(disk, fat, &dir, directory.count,
                                      grow ? &extra : NULL, &file, &id);
    if (allocation) {
        error = allocation > 0 ? "QubIDE partition has insufficient free space" :
                               "QubIDE allocation map or checksum is inconsistent";
        goto done;
    }
    put_word(new_map + 0x14, word(old_map + 0x14) - file.count - grow);
    put_longword(new_map + 0x10, longword(old_map + 0x10) + 1);
    if (new_map[0xfb] & 1)
        put_longword(new_map + 0xfc, fat_checksum(disk, fat));

    uint64_t slot_offset = at_boundary ? (uint64_t)extra * disk->block_size :
                                        chain_offset(disk, &directory, pos);
    make_header(entry, target, length, id, date, data_space);
    if (write_blocks(disk, &file, src, length - DIR_SIZE, entry))
        goto done;
    if (grow) {
        struct chain space = {&extra, 1};
        if (write_blocks(disk, &space, NULL, 0, entry))
            goto done;
    } else if (pos == dir_length &&
               read_image(disk, slot_offset, old_slot, DIR_SIZE)) {
        goto done;
    }
    if (sync_image(disk))
        goto done;

    writes[nwrites++] = (struct metadata_write){0, old_map, new_map, map_bytes};
    if (!grow)
        writes[nwrites++] = (struct metadata_write){slot_offset, old_slot, entry, DIR_SIZE};
    memcpy(new_dir, old_dir, DIR_SIZE);
    if (pos == dir_length)
        put_longword(new_dir, dir_length + DIR_SIZE);
    put_longword(new_dir + 0x34, (uint32_t)((int64_t)time(NULL) + QDOS_EPOCH));
    put_word(new_dir + 0x38, word(old_dir + 0x38) + 1);
    writes[nwrites++] = (struct metadata_write){
        chain_offset(disk, &directory, 0), old_dir, new_dir, DIR_SIZE
    };
    if (write_metadata(disk, writes, nwrites))
        goto done;

    memcpy(disk->header, new_map, FAT_OFFSET);
    memcpy(disk->fat, fat, fat_bytes);
    result = 0;

done:
    if (result)
        fprintf(stderr, "%s: %s\n", error, source);
    if (src)
        fclose(src);
    free(file.blocks);
    free(directory.blocks);
    free(old_map);
    free(new_map);
    return result;
}

static int image_info(const struct image *disk)
{
    printf("QubIDE QLW1 (%s), partition %u\n", disk->swapped ? "word-swapped" : "big-endian",
           disk->slot);
    printf("Medium name: %.10s\n", disk->header + 4);
    printf("Start sector: %" PRIu64 "\n", disk->base / SECTOR);
    printf("Sectors per block: %u\n", disk->block_size / SECTOR);
    printf("Free blocks: %u/%u\n", word(disk->header + 0x14), disk->total);
    printf("Partitions:");
    for (unsigned slot = 1; slot <= PARTITIONS; slot++) {
        if (word(disk->disk_header + partition_offset(slot)))
            printf(" %u", slot);
    }
    return puts("") == EOF ? -1 : 0;
}

static int command(struct image *disk, const struct entry *root,
                   struct entry *cwd, char *line)
{
    char *redirect = strchr(line, '>');
    char *out_name = NULL;
    char *cmd, *arg;
    int result = 0;

    if (redirect) {
        *redirect++ = '\0';
        out_name = redirect + strspn(redirect, " \t");
        out_name[strcspn(out_name, "\r\n")] = '\0';
        size_t len = strlen(out_name);
        while (len && isspace((unsigned char)out_name[len - 1]))
            out_name[--len] = '\0';
    }

    cmd = strtok(line, " \t\r\n");
    if (!cmd)
        return 0;
    arg = strtok(NULL, " \t\r\n");
    char *second = strtok(NULL, " \t\r\n");
    if (!strcmp(cmd, "wr")) {
        if (!arg || out_name || strtok(NULL, " \t\r\n"))
            goto usage;
        char name[MAX_NAME + 1];
        if (!second) {
            const char *base = arg;
            for (const char *p = arg; *p; p++)
                if (*p == '/' || *p == '\\')
                    base = p + 1;
            if (!*base || strlen(base) > MAX_NAME)
                goto usage;
            strcpy(name, base);
            for (char *p = name; *p; p++)
                if (*p == '.')
                    *p = '_';
            second = name;
        }
        const struct entry *start = second[0] == '/' ? root : cwd;
        return import_file(disk, start, arg, second + (second[0] == '/'));
    }
    if (second || (out_name && (!*out_name || *out_name == '>')))
        goto usage;

    int extract = !strcmp(cmd, "cat") || !strcmp(cmd, "cp");
    int list = !strcmp(cmd, "ls") || !strcmp(cmd, "lslr") || !strcmp(cmd, "dump");
    int cd = !strcmp(cmd, "cd");
    if ((extract && !arg) || (!extract && !cd && arg) ||
        (out_name && !extract && !list))
        goto usage;

    if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit"))
        return 1;
    if (!strcmp(cmd, "help")) {
        puts("QubIDE commands: info, ls, lslr, dump, cd [DIR], pwd, cat FILE, cp FILE > OUTPUT, wr HOSTFILE [NAME], quit");
        return 0;
    }
    if (!strcmp(cmd, "info"))
        return image_info(disk);
    if (!strcmp(cmd, "pwd"))
        return puts(cwd->name[0] ? cwd->name : "/") == EOF ? -1 : 0;

    struct entry item;
    if (extract || cd) {
        if (cd && (!arg || !strcmp(arg, "/") || !strcmp(arg, "_"))) {
            *cwd = *root;
            return 0;
        }
        if (cd && !strcmp(arg, "."))
            return 0;
        size_t len = strlen(arg);
        if (cd && len && arg[len - 1] == '_')
            arg[len - 1] = '\0';

        char target[MAX_NAME + 1];
        const struct entry *start = cwd;
        int written;
        if (cd && !strcmp(arg, "..")) {
            struct entry parent;
            if (!cwd->name[0])
                return 0;
            result = walk_directory(disk, root, cwd->name, &item, &parent, 0, NULL, 0);
            if (result != 1)
                goto io_error;
            *cwd = parent;
            return 0;
        }
        if (*arg == '/') {
            start = root;
            arg++;
        }
        written = start->name[0] ? snprintf(target, sizeof(target), "%s_%s", start->name, arg) :
                                   snprintf(target, sizeof(target), "%s", arg);
        if (written <= 0 || written >= (int)sizeof(target))
            goto usage;
        result = walk_directory(disk, start, target, &item, NULL, 0, NULL, 0);
        if (result < 0)
            goto io_error;
        if (!result || (item.type == DIRECTORY) != cd) {
            fprintf(stderr, "QubIDE %s not found: %s\n", cd ? "directory" : "file", arg);
            return -1;
        }
        if (cd) {
            struct chain chain;
            unsigned char header[DIR_SIZE];
            if (directory_chain(disk, &item, &chain, header))
                goto io_error;
            free(chain.blocks);
            *cwd = item;
            return 0;
        }
    } else if (!list) {
        goto usage;
    }

    FILE *out = stdout;
    if (out_name) {
        /* Exclusive creation also protects the source image from redirection. */
        int fd = open(out_name, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd < 0) {
            perror(out_name);
            return -1;
        }
        out = fdopen(fd, "wb");
        if (!out) {
            close(fd);
            unlink(out_name);
            perror(out_name);
            return -1;
        }
    }
    result = extract ? copy_file(disk, &item, out) :
        walk_directory(disk, cwd, NULL, NULL, NULL, !strcmp(cmd, "lslr"), out, !strcmp(cmd, "dump"));
    if (out_name) {
        if (fclose(out))
            result = -1;
        if (result < 0)
            unlink(out_name);
    } else if (fflush(out)) {
        result = -1;
    }
    if (result >= 0)
        return 0;

io_error:
    fputs("QubIDE read or output failed\n", stderr);
    return -1;

usage:
    fprintf(stderr, "Invalid QubIDE command or arguments: %s (see help)\n", cmd);
    return -1;
}

int qxqub_run(const char *path, int writable, const char *single, char *(*read_command)(void))
{
    struct image disk = {.writable = writable};
    struct entry root, cwd;
    int status = 1;

    if (open_image(&disk, path) || read_root(&disk, &root))
        goto done;
    cwd = root;
    status = 0;
    for (;;) {
        char *line = single ? strdup(single) : read_command();
        if (!line) {
            status |= single != NULL;
            break;
        }
        int result = command(&disk, &root, &cwd, line);
        free(line);
        if (result < 0)
            status = 1;
        if (single || result > 0 || disk.write_failed)
            break;
    }

done:
    free(disk.fat);
    if (disk.fp)
        fclose(disk.fp);
    return status;
}
