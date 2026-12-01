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
#include "qlconfig.h"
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
    int swapped, writable, write_failed, borrowed;
    unsigned slot, block_size, mapping, total;
    unsigned char disk_header[SECTOR], header[SECTOR];
    unsigned char *fat;
};

struct entry {
    uint32_t length, data, date;
    uint64_t offset;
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

static char *image_filename(const char *path, const char *suffix)
{
    size_t len = suffix ? (size_t)(suffix - path) : strlen(path);
    char *name = malloc(len + 1);
    if (name) {
        memcpy(name, path, len);
        name[len] = '\0';
    }
    return name;
}

static int open_image(struct image *disk, const char *path, FILE *borrowed)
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
        char *name = image_filename(path, suffix);
        if (!name)
            return -1;
        disk->fp = borrowed ? borrowed : fopen(name, disk->writable ? "r+b" : "rb");
        free(name);
        disk->slot = slot;
    } else {
        disk->fp = borrowed ? borrowed : fopen(path, disk->writable ? "r+b" : "rb");
    }
    disk->borrowed = borrowed != NULL;
    if (!disk->fp) {
        perror(path);
        return -1;
    }

    if (disk->writable && !borrowed && setvbuf(disk->fp, NULL, _IONBF, 0)) {
        fputs("Cannot configure QubIDE image for writing\n", stderr);
        return -1;
    }
    if (disk->writable && !borrowed && lock_image(disk->fp))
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
    entry->date = longword(bytes + 0x34);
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
        item.offset = offset;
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

static int valid_fat(const struct image *disk)
{
    unsigned free_blocks = 0;
    for (unsigned i = 0; i < disk->total; i++)
        free_blocks += disk->fat[4 * i] == 0xff;
    return free_blocks == word(disk->header + 0x14) &&
           (!(disk->header[0xfb] & 1) ||
            fat_checksum(disk, disk->fat) == longword(disk->header + 0xfc));
}

static int require_write(struct image *disk)
{
    struct stat st;
    if (!disk->writable) {
        fputs("QubIDE write requires -w or RW\n", stderr);
        return -1;
    }
    if (fstat(fileno(disk->fp), &st) || writable_volume(disk, &st)) {
        fputs("QubIDE partition exceeds the image or overlaps another partition\n", stderr);
        return -1;
    }
    if (!valid_fat(disk)) {
        fputs("QubIDE allocation map or checksum is inconsistent\n", stderr);
        return -1;
    }
    return 0;
}

static int stage_allocation(const struct image *disk, unsigned char *fat,
                            const struct entry *dir, unsigned dir_logical,
                            unsigned *extra, struct chain *file, unsigned *number)
{
    unsigned char used[MAX_FILE + 1] = {0};
    size_t count = 0;

    for (unsigned i = 0; i < disk->total; i++) {
        unsigned id = word(fat + 4 * i);
        if (id <= MAX_FILE)
            used[id] = 1;
    }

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

static unsigned char *snapshot_map(const struct image *disk)
{
    size_t bytes = disk->total * 4;
    unsigned char *map = malloc(FAT_OFFSET + bytes);
    if (map) {
        memcpy(map, disk->header, FAT_OFFSET);
        memcpy(map + FAT_OFFSET, disk->fat, bytes);
    }
    return map;
}

static void update_map(const struct image *disk, unsigned char *map)
{
    unsigned free_blocks = 0;
    for (unsigned i = 0; i < disk->total; i++)
        free_blocks += map[FAT_OFFSET + 4 * i] == 0xff;
    put_word(map + 0x14, free_blocks);
    put_longword(map + 0x10, longword(map + 0x10) + 1);
    if (map[0xfb] & 1)
        put_longword(map + 0xfc, fat_checksum(disk, map + FAT_OFFSET));
}

static void cache_map(struct image *disk, const unsigned char *map)
{
    memcpy(disk->header, map, FAT_OFFSET);
    memcpy(disk->fat, map + FAT_OFFSET, disk->total * 4);
}

static void release_blocks(const struct image *disk, unsigned char *fat, unsigned id)
{
    for (unsigned i = disk->mapping; i < disk->total; i++)
        if (word(fat + 4 * i) == id)
            put_longword(fat + 4 * i, UINT32_MAX);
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

static int put_entry(struct image *disk, const struct entry *start, const char *source,
                     const char *name, FILE *src, uint64_t size, uint32_t date,
                     unsigned type, uint32_t data_space, int ensure_directory)
{
    struct entry dir = *start, match;
    struct chain directory = {0}, file = {0};
    unsigned char old_dir[DIR_SIZE], new_dir[DIR_SIZE], old_slot[DIR_SIZE], entry[DIR_SIZE];
    unsigned char *old_map = NULL, *new_map = NULL;
    struct metadata_write writes[3];
    size_t nwrites = 0;
    uint32_t pos, dir_length;
    unsigned id = 0, extra = 0;
    const char *error = "QubIDE file import failed";
    int result = -1;

    if (require_write(disk))
        return -1;
    if (size >= (UINT64_C(1) << 16) * SECTOR - DIR_SIZE) {
        fputs("QubIDE import source exceeds the driver file-size limit\n", stderr);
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
        if (ensure_directory && match.type == DIRECTORY)
            return 0;
        if (type == DIRECTORY || match.type == DIRECTORY || match.number <= 1 ||
            match.number == dir.number) {
            error = "QubIDE destination already exists";
            goto done;
        }
    }
    size_t prefix = strlen(dir.name);
    if (prefix && (disk->header[0xfb] & 2))
        memcpy(target, dir.name, prefix);
    if (prefix && strlen(target) == prefix + 1) {
        error = "Invalid QubIDE destination name";
        goto done;
    }

    uint32_t length = (uint32_t)size + DIR_SIZE;
    file.count = (length + disk->block_size - 1) / disk->block_size;
    if (file.count > disk->total) {
        error = "QubIDE partition has insufficient free space";
        goto done;
    }
    file.blocks = malloc(file.count * sizeof(*file.blocks));
    if (!file.blocks || directory_chain(disk, &dir, &directory, old_dir))
        goto done;
    dir_length = longword(old_dir);
    uint32_t spare = dir_length;
    for (pos = DIR_SIZE; pos < dir_length; pos += DIR_SIZE) {
        uint64_t offset = chain_offset(disk, &directory, pos);
        if (read_image(disk, offset, old_slot, DIR_SIZE))
            goto done;
        if (found && offset == match.offset)
            break;
        if (!found && !word(old_slot + 0x0e) && spare == dir_length)
            spare = pos;
        /* A new directory would hide flat files with the same prefix. */
        if (type == DIRECTORY) {
            struct entry existing;
            decode_entry(&existing, old_slot);
            size_t target_len = strlen(target);
            if (strlen(existing.name) > target_len && existing.name[target_len] == '_' &&
                name_equal(existing.name, target, target_len)) {
                error = "QubIDE directory would hide existing files";
                goto done;
            }
        }
    }
    if (found && pos == dir_length)
        goto done;
    if (!found)
        pos = spare;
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
    old_map = snapshot_map(disk);
    new_map = malloc(map_bytes);
    if (!old_map || !new_map)
        goto done;
    memcpy(new_map, old_map, map_bytes);
    unsigned char *fat = new_map + FAT_OFFSET;
    int allocation = stage_allocation(disk, fat, &dir, directory.count,
                                      grow ? &extra : NULL, &file, &id);
    if (allocation) {
        error = allocation > 0 ? "QubIDE partition has insufficient free space" :
                               "QubIDE allocation map or checksum is inconsistent";
        goto done;
    }
    if (found)
        release_blocks(disk, fat, match.number);
    update_map(disk, new_map);

    uint64_t slot_offset = at_boundary ? (uint64_t)extra * disk->block_size :
                                        chain_offset(disk, &directory, pos);
    make_header(entry, target, length, id, date, data_space);
    entry[5] = type;
    if (write_blocks(disk, &file, src, length - DIR_SIZE, entry))
        goto done;
    if (grow) {
        struct chain space = {&extra, 1};
        if (write_blocks(disk, &space, NULL, 0, entry))
            goto done;
    } else if (read_image(disk, slot_offset, old_slot, DIR_SIZE)) {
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

    cache_map(disk, new_map);
    result = 0;

done:
    if (result)
        fprintf(stderr, "%s: %s\n", error, source);
    free(file.blocks);
    free(directory.blocks);
    free(old_map);
    free(new_map);
    return result;
}

static int import_file(struct image *disk, const struct entry *start,
                       const char *source, const char *name, int text)
{
    struct stat image_stat, st;
    if (!disk->writable) {
        fputs("QubIDE write requires -w or RW\n", stderr);
        return -1;
    }
    if (stat(source, &st) || fstat(fileno(disk->fp), &image_stat)) {
        perror(source);
        return -1;
    }
    if (!S_ISREG(st.st_mode) ||
        (image_stat.st_ino && st.st_dev == image_stat.st_dev && st.st_ino == image_stat.st_ino)) {
        fputs("QubIDE import source must be a separate regular file\n", stderr);
        return -1;
    }

    FILE *src = fopen(source, text ? "r" : "rb");
    if (!src) {
        perror(source);
        return -1;
    }
    int result = -1;
    uint32_t data_space = 0;
    if (fstat(fileno(src), &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
        goto done;
    if (image_stat.st_ino && st.st_dev == image_stat.st_dev && st.st_ino == image_stat.st_ino) {
        disk->write_failed = 1;
        fputs("QubIDE import source must be a separate regular file\n", stderr);
        goto done;
    }
    uint64_t length = st.st_size;
    if (text) {
        /* Measure the translated stream, which can be shorter than the host file. */
        FILE *translated = tmpfile();
        if (!translated)
            goto done;
        unsigned char buf[8192];
        size_t n;
        length = 0;
        while ((n = fread(buf, 1, sizeof(buf), src)) != 0) {
            length += n;
            if (length >= (UINT64_C(1) << 16) * SECTOR ||
                fwrite(buf, 1, n, translated) != n)
                break;
        }
        int failed = n || ferror(src) || fseeko(translated, 0, SEEK_SET);
        fclose(src);
        src = translated;
        if (failed)
            goto done;
    } else if (length >= 8) {
        unsigned char trailer[8];
        if (fseeko(src, st.st_size - 8, SEEK_SET) ||
            fread(trailer, 1, 8, src) != 8 || fseeko(src, 0, SEEK_SET))
            goto done;
        if (!memcmp(trailer, "XTcc", 4))
            data_space = longword(trailer + 4);
    }
    result = put_entry(disk, start, source, name, src, length,
                       (uint32_t)((int64_t)st.st_mtime + QDOS_EPOCH), data_space ? 1 : 0,
                       data_space, 0);
done:
    fclose(src);
    return result;
}

static int find_entry(struct image *disk, const struct entry *start, const char *name,
                      struct entry *item, struct entry *parent)
{
    char target[MAX_NAME + 1];
    int n = start->name[0] ? snprintf(target, sizeof(target), "%s_%s", start->name, name) :
                            snprintf(target, sizeof(target), "%s", name);
    if (!*name || n < 0 || n > MAX_NAME)
        return -1;
    return walk_directory(disk, start, target, item, parent, 0, NULL, 0);
}

static int remove_entry(struct image *disk, const struct entry *start,
                        const char *name, int directory, const struct entry *cwd)
{
    struct entry item, parent;
    unsigned char old_slot[DIR_SIZE], blank[DIR_SIZE] = {0};
    unsigned char old_header[DIR_SIZE], new_header[DIR_SIZE];
    unsigned char *old_map = NULL, *new_map = NULL;
    int result = -1;

    if (require_write(disk))
        return -1;
    if (find_entry(disk, start, name, &item, &parent) != 1 || item.number <= 1 ||
        item.number == parent.number || (item.type == DIRECTORY) != directory) {
        fprintf(stderr, "QubIDE %s not found: %s\n", directory ? "directory" : "file", name);
        return -1;
    }
    if (directory) {
        size_t len = strlen(item.name);
        if (strlen(cwd->name) >= len && name_equal(cwd->name, item.name, len) &&
            (cwd->name[len] == '_' || !cwd->name[len])) {
            fputs("Cannot remove the current QubIDE directory or its parent\n", stderr);
            return -1;
        }
        struct chain chain;
        unsigned char header[DIR_SIZE], bytes[DIR_SIZE];
        if (directory_chain(disk, &item, &chain, header))
            return -1;
        int empty = 1;
        for (uint32_t pos = DIR_SIZE; pos < longword(header); pos += DIR_SIZE) {
            if (read_image(disk, chain_offset(disk, &chain, pos), bytes, sizeof(bytes)) ||
                word(bytes + 0x0e)) {
                empty = 0;
                break;
            }
        }
        free(chain.blocks);
        if (!empty) {
            fputs("QubIDE directory must be empty\n", stderr);
            return -1;
        }
    }
    unsigned parent_block = first_fat_block(disk, parent.number, 0);
    if (parent_block == disk->total)
        return -1;
    uint64_t header_offset = (uint64_t)parent_block * disk->block_size;
    if (read_image(disk, header_offset, old_header, sizeof(old_header)) ||
        read_image(disk, item.offset, old_slot, sizeof(old_slot)))
        return -1;

    size_t bytes = FAT_OFFSET + 4 * disk->total;
    old_map = snapshot_map(disk);
    new_map = snapshot_map(disk);
    if (!old_map || !new_map)
        goto done;
    release_blocks(disk, new_map + FAT_OFFSET, item.number);
    update_map(disk, new_map);
    memcpy(new_header, old_header, DIR_SIZE);
    put_longword(new_header + 0x34, (uint32_t)((int64_t)time(NULL) + QDOS_EPOCH));
    put_word(new_header + 0x38, word(old_header + 0x38) + 1);
    struct metadata_write writes[] = {
        {item.offset, old_slot, blank, DIR_SIZE},
        {header_offset, old_header, new_header, DIR_SIZE},
        {0, old_map, new_map, bytes}
    };
    if (!write_metadata(disk, writes, 3)) {
        cache_map(disk, new_map);
        result = 0;
    }
done:
    free(old_map);
    free(new_map);
    return result;
}

static int init_volume(struct image *disk, char **labels)
{
    if (require_write(disk))
        return -1;
    unsigned char *old_map = snapshot_map(disk), *new_map = snapshot_map(disk);
    unsigned char old_dir[2][DIR_SIZE], empty[DIR_SIZE] = {0};
    unsigned reserved[2], n = 0;
    int result = -1;

    if (!old_map || !new_map)
        goto done;
    memset(new_map + 4, ' ', 10);
    for (size_t i = 0, used = 0; labels[i] && used < 10; i++) {
        if (i)
            used++;
        size_t count = strlen(labels[i]);
        if (count > 10 - used)
            count = 10 - used;
        memcpy(new_map + 4 + used, labels[i], count);
        used += count;
    }
    unsigned char *fat = new_map + FAT_OFFSET;
    for (unsigned i = 0; i < disk->total; i++) {
        unsigned char *record = fat + 4 * i;
        if (i < disk->mapping) {
            put_word(record, 0xfeff);
            put_word(record + 2, i);
        } else if (word(record) != 0xfefe) {
            if (n < 2) {
                reserved[n] = i;
                put_longword(record, (uint32_t)n++ << 16);
            } else {
                put_longword(record, UINT32_MAX);
            }
        }
    }
    if (n != 2)
        goto done;
    update_map(disk, new_map);
    put_longword(empty, DIR_SIZE);
    empty[5] = DIRECTORY;
    struct metadata_write writes[3] = {{0, old_map, new_map, FAT_OFFSET + 4 * disk->total}};
    for (unsigned i = 0; i < 2; i++) {
        uint64_t offset = (uint64_t)reserved[i] * disk->block_size;
        if (read_image(disk, offset, old_dir[i], DIR_SIZE))
            goto done;
        writes[i + 1] = (struct metadata_write){offset, old_dir[i], empty, DIR_SIZE};
    }
    if (!write_metadata(disk, writes, 3)) {
        cache_map(disk, new_map);
        result = 0;
    }
done:
    free(old_map);
    free(new_map);
    return result;
}

static int image_info(const struct image *disk, FILE *out)
{
    fprintf(out, "QubIDE QLW1 (%s), partition %u\n", disk->swapped ? "word-swapped" : "big-endian",
           disk->slot);
    fprintf(out, "Medium name: %.10s\n", disk->header + 4);
    fprintf(out, "Start sector: %" PRIu64 "\n", disk->base / SECTOR);
    fprintf(out, "Sectors per block: %u\n", disk->block_size / SECTOR);
    fprintf(out, "Free blocks: %u/%u\n", word(disk->header + 0x14), disk->total);
    fprintf(out, "Partitions:");
    for (unsigned slot = 1; slot <= PARTITIONS; slot++) {
        if (word(disk->disk_header + partition_offset(slot)))
            fprintf(out, " %u", slot);
    }
    return fputc('\n', out) == EOF || ferror(out) ? -1 : 0;
}

struct qxqub {
    struct image disk;
    struct entry root, cwd;
    char *path;
};

static struct qxqub *open_session(const char *path, int writable, FILE *borrowed);

size_t qxqub_prefix_length(const struct qxqub *session)
{
    return session->cwd.name[0] ? strlen(session->cwd.name) + 1 : 0;
}

static int same_image(const struct image *disk, const char *path, int partition_suffix)
{
    const char *suffix = partition_suffix ? strrchr(path, '#') : NULL;
    char *name = suffix ? image_filename(path, suffix) : NULL;
    struct stat current, other;
    int result = (suffix && !name) || fstat(fileno(disk->fp), &current) ||
                 stat(name ? name : path, &other) ? -1 :
                 (current.st_ino && current.st_ino == other.st_ino && current.st_dev == other.st_dev);
    free(name);
    return result;
}

int qxqub_check_archive(struct qxqub *session, const char *path)
{
    int same = same_image(&session->disk, path, 0);
    if (same < 0)
        perror(path);
    if (same > 0)
        fputs("QubIDE archive must be a separate file\n", stderr);
    return same ? -1 : require_write(&session->disk);
}

int qxqub_zip_entry(struct qxqub *session, const char *name, FILE *src, uint32_t length,
                    time_t date, uint32_t data_space)
{
    return put_entry(&session->disk, &session->cwd, name, name, src, length,
                     (uint32_t)((int64_t)date + QDOS_EPOCH),
                     src ? (data_space ? 1 : 0) : DIRECTORY, data_space, !src);
}

int qxqub_geometry(struct qxqub *session, const char *sectors, const char *heads, FILE *out)
{
    struct image *disk = &session->disk;
    char *send, *hend;
    unsigned long spt = strtoul(sectors, &send, 0), h = strtoul(heads, &hend, 0);
    if (!*sectors || !*heads || *send || *hend || spt < 1 || spt > 63 || h < 1 || h > 16)
        return 1;

    unsigned spc = spt * h;
    uint64_t total_sectors = (uint64_t)disk->total * (disk->block_size / SECTOR);
    if (disk->slot != 1 || disk->base || total_sectors % spc || total_sectors / spc > UINT16_MAX) {
        fputs("QubIDE geometry must cover the entire partition in whole cylinders\n", stderr);
        return -1;
    }
    for (unsigned slot = 2; slot <= PARTITIONS; slot++) {
        if (word(disk->disk_header + partition_offset(slot))) {
            fputs("Changing QubIDE geometry requires a single-partition image\n", stderr);
            return -1;
        }
    }
    if (require_write(disk))
        return -1;
    unsigned char updated[FAT_OFFSET];
    memcpy(updated, disk->header, sizeof(updated));
    put_word(updated + 0x1a, spt);
    put_word(updated + 0x1c, spc);
    put_word(updated + 0x1e, total_sectors / spc);
    put_word(updated + 0x5a, total_sectors / spc);
    updated[0x2a] = h;
    struct metadata_write write = {0, disk->header, updated, sizeof(updated)};
    if (write_metadata(disk, &write, 1))
        return -1;
    memcpy(disk->header, updated, sizeof(updated));
    memcpy(disk->disk_header, updated, sizeof(updated));
    return fprintf(out, "QubIDE geometry: %lu sectors per track, %lu heads\n", spt, h) < 0 ? -1 : 0;
}

static int clone_directory(struct image *from, const struct entry *source,
                           struct image *to, const struct entry *dest)
{
    struct chain chain;
    unsigned char header[DIR_SIZE];
    size_t skip = source->name[0] ? strlen(source->name) + 1 : 0;
    int result = 0;
    if (directory_chain(from, source, &chain, header))
        return -1;
    for (uint32_t pos = DIR_SIZE; pos < longword(header); pos += DIR_SIZE) {
        unsigned char bytes[DIR_SIZE];
        struct entry item;
        if (read_image(from, chain_offset(from, &chain, pos), bytes, DIR_SIZE)) {
            result = -1;
            break;
        }
        decode_entry(&item, bytes);
        if (!item.number || item.length < DIR_SIZE || strlen(item.name) <= skip)
            continue;
        if (skip && (!name_equal(source->name, item.name, skip - 1) || item.name[skip - 1] != '_')) {
            result = -1;
            break;
        }
        const char *name = item.name + skip;
        if (item.type == DIRECTORY) {
            struct entry child;
            if (put_entry(to, dest, name, name, NULL, 0, item.date, DIRECTORY, 0, 1) ||
                find_entry(to, dest, name, &child, NULL) != 1 ||
                clone_directory(from, &item, to, &child)) {
                result = -1;
                break;
            }
        } else {
            FILE *tmp = tmpfile();
            if (!tmp) {
                result = -1;
                break;
            }
            result = copy_file(from, &item, tmp) || fseeko(tmp, 0, SEEK_SET) ||
                     put_entry(to, dest, name, name, tmp, item.length - DIR_SIZE,
                               item.date, item.type, item.data, 0);
            fclose(tmp);
            if (result)
                break;
        }
    }
    free(chain.blocks);
    return result;
}

static int clone_path(struct qxqub *session, char *path, int create, struct entry *dir)
{
    const struct entry *start = path[0] == '/' ? &session->root : &session->cwd;
    if (path[0] == '/')
        path++;
    size_t len = strlen(path);
    if (len && path[len - 1] == '_')
        path[len - 1] = '\0';
    if (!*path) {
        *dir = *start;
        return 0;
    }
    if (create && put_entry(&session->disk, start, path, path, NULL, 0,
                            (uint32_t)((int64_t)time(NULL) + QDOS_EPOCH), DIRECTORY, 0, 1))
        return -1;
    return find_entry(&session->disk, start, path, dir, NULL) == 1 && dir->type == DIRECTORY ? 0 : -1;
}

static char *clone_separator(char *path)
{
    char *sep = strrchr(path, ':');
#if defined(_WIN32) || defined(GO32)
    if (sep == path + 1 && isalpha((unsigned char)*path))
        sep = NULL;
#endif
#ifdef GO32
    if (strchr(path, ';'))
        sep = strrchr(path, ';');
#endif
    return sep;
}

static int clone_image(struct qxqub *current, char *from_name, char *to_name)
{
    char *from_sep = clone_separator(from_name);
    char *to_sep = clone_separator(to_name);
    if (!!from_sep == !!to_sep) {
        fputs("Use clone IMAGE:DIR DIR or clone DIR IMAGE:DIR\n", stderr);
        return -1;
    }
    char *path = from_sep ? from_name : to_name;
    char *sep = from_sep ? from_sep : to_sep;
    *sep = '\0';
    int same = same_image(&current->disk, path, 1);
    if (same < 0) {
        perror(path);
        return -1;
    }
    if (same && to_sep && !current->disk.writable) {
        fputs("Use RW before cloning to another partition of this image\n", stderr);
        return -1;
    }

    struct qxqub *external = open_session(path, to_sep != NULL, same ? current->disk.fp : NULL);
    if (!external)
        return -1;
    int result = -1;
    if (same && external->disk.slot == current->disk.slot) {
        fputs("Clone requires a different image or partition\n", stderr);
        goto done;
    }

    struct qxqub *source = from_sep ? external : current;
    struct qxqub *dest = to_sep ? external : current;
    struct entry from, to;
    if (require_write(&dest->disk) ||
        clone_path(source, from_sep ? from_sep + 1 : from_name, 0, &from) ||
        clone_path(dest, to_sep ? to_sep + 1 : to_name, 1, &to) ||
        clone_directory(&source->disk, &from, &dest->disk, &to)) {
        fputs("QubIDE clone failed\n", stderr);
    } else {
        result = 0;
    }
done:
    if (same && external->disk.write_failed)
        current->disk.write_failed = 1;
    qxqub_close(external);
    return result;
}

static int config_qubide_read(void *disk, uint64_t offset, unsigned char *buf, size_t len)
{
    return read_image(disk, offset, buf, len);
}

static int config_qubide_write(void *disk, uint64_t offset, unsigned char *buf, size_t len)
{
    struct image *image = disk;
    clearerr(image->fp);
    return write_image(image, offset, buf, len);
}

static int config_qubide_sync(void *disk)
{
    return sync_image(disk);
}

static int config_qubide(struct qxqub *session, char **args, FILE *out)
{
    if (!args[0]) {
        fputs("Use config FILE [ITEM=VALUE ...]\n", stderr);
        return 1;
    }
    struct image *disk = &session->disk;
    int absolute = args[0][0] == '/';
    struct entry file;
    if (find_entry(disk, absolute ? &session->root : &session->cwd,
                   args[0] + absolute, &file, NULL) != 1 || file.type == DIRECTORY) {
        fprintf(stderr, "CONFIG file not found: %s\n", args[0]);
        return -1;
    }
    if (args[1] && require_write(disk))
        return -1;

    struct chain chain;
    if (file_chain(disk, &file, &chain)) {
        fputs("Cannot read QubIDE file allocation for CONFIG\n", stderr);
        return -1;
    }
    struct qcfx_extent *extents = calloc(chain.count, sizeof(*extents));
    if (!extents) {
        free(chain.blocks);
        return -1;
    }
    size_t remaining = file.length;
    for (size_t i = 0; i < chain.count; i++) {
        size_t header = i ? 0 : DIR_SIZE;
        size_t length = remaining < disk->block_size ? remaining : disk->block_size;
        extents[i] = (struct qcfx_extent){
            (uint64_t)chain.blocks[i] * disk->block_size + header, length - header
        };
        remaining -= length;
    }
    int result = qcfx_configure(disk, extents, chain.count, disk->swapped,
                                config_qubide_read, disk->writable ? config_qubide_write : NULL,
                                config_qubide_sync, args + 1, out);
    if (result == -2)
        disk->write_failed = 1;
    free(extents);
    free(chain.blocks);
    return result;
}

int qxqub_execute(struct qxqub *session, enum qxqub_command command, char **args, FILE *out)
{
    struct image *disk = &session->disk;
    const struct entry *root = &session->root;
    struct entry *cwd = &session->cwd;
    char *arg = args[0];
    int result;

    if (command == QUB_CONFIG)
        return config_qubide(session, args, out);
    if (command == QUB_CLONE)
        return arg && args[1] && !args[2] ? clone_image(session, arg, args[1]) : 1;
    if (command == QUB_INIT) {
        if (!arg)
            return 1;
        if (init_volume(disk, args) || read_root(disk, &session->root))
            return -1;
        *cwd = *root;
        return 0;
    }
    if (command == QUB_RM || command == QUB_RMDIR || command == QUB_MKDIR) {
        if (!arg || args[1])
            return 1;
        size_t len = strlen(arg);
        if (len && arg[len - 1] == '_' && command != QUB_RM)
            arg[len - 1] = '\0';
        const struct entry *start = arg[0] == '/' ? root : cwd;
        const char *name = arg + (arg[0] == '/');
        if (command == QUB_MKDIR)
            return put_entry(disk, start, arg, name, NULL, 0,
                             (uint32_t)((int64_t)time(NULL) + QDOS_EPOCH), DIRECTORY, 0, 0);
        return remove_entry(disk, start, name, command == QUB_RMDIR, cwd);
    }
    if (command == QUB_WR || command == QUB_TWR) {
        if (!arg || (args[1] && args[2]))
            return 1;
        char name[MAX_NAME + 1];
        const char *dest = args[1];
        if (!dest) {
            const char *base = arg;
            for (const char *p = arg; *p; p++)
                if (*p == '/' || *p == '\\')
                    base = p + 1;
            if (!*base || strlen(base) > MAX_NAME)
                return 1;
            strcpy(name, base);
            for (char *p = name; *p; p++)
                if (*p == '.')
                    *p = '_';
            dest = name;
        }
        return import_file(disk, dest[0] == '/' ? root : cwd, arg, dest + (dest[0] == '/'),
                           command == QUB_TWR);
    }

    int extract = command == QUB_CP;
    int cd = command == QUB_CD;
    if ((arg && (args[1] || (!extract && !cd))) || (extract && !arg))
        return 1;

    if (command == QUB_INFO)
        return image_info(disk, out);
    if (command == QUB_PWD)
        return fprintf(out, "%s\n", cwd->name[0] ? cwd->name : "/") < 0 ? -1 : 0;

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
            return 1;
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
    }

    result = extract ? copy_file(disk, &item, out) :
        walk_directory(disk, cwd, NULL, NULL, NULL, command == QUB_LSLR, out, command == QUB_DUMP);
    if (!result)
        return 0;

io_error:
    fputs("QubIDE read or output failed\n", stderr);
    return -1;
}

static struct qxqub *open_session(const char *path, int writable, FILE *borrowed)
{
    struct qxqub *session = calloc(1, sizeof(*session));
    if (!session) {
        perror("QubIDE session");
        return NULL;
    }
    session->disk.writable = writable;
    session->path = strdup(path);
    if (!session->path || open_image(&session->disk, path, borrowed) || read_root(&session->disk, &session->root)) {
        qxqub_close(session);
        return NULL;
    }
    session->cwd = session->root;
    return session;
}

struct qxqub *qxqub_open(const char *path, int writable)
{
    return open_session(path, writable, NULL);
}

void qxqub_close(struct qxqub *session)
{
    if (!session)
        return;
    free(session->path);
    free(session->disk.fat);
    if (session->disk.fp && !session->disk.borrowed)
        fclose(session->disk.fp);
    free(session);
}

int qxqub_set_mode(struct qxqub **session, int writable)
{
    struct qxqub *old = *session;
    int original = old->disk.writable;
    if (original == writable)
        return 0;
    char *path = old->path;
    struct entry cwd = old->cwd;
    old->path = NULL;
    qxqub_close(old);
    *session = qxqub_open(path, writable);
    int result = *session ? 0 : -1;
    if (!*session)
        *session = qxqub_open(path, original);
    free(path);
    if (*session && cwd.name[0]) {
        struct entry current;
        if (find_entry(&(*session)->disk, &(*session)->root, cwd.name, &current, NULL) == 1 &&
            current.type == DIRECTORY)
            (*session)->cwd = current;
    }
    return result;
}

int qxqub_write_failed(const struct qxqub *session)
{
    return session && session->disk.write_failed;
}
