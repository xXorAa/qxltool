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
#include <unistd.h>
#include <sys/types.h>

#include "qubide.h"
#include "q40card.h"

enum {
    SECTOR = 512, FAT_OFFSET = 0x100, DIR_SIZE = 64, MAX_NAME = 36,
    DIRECTORY = 255, MAX_FILE = 0xfefd, PARTITIONS = 32
};

struct image {
    FILE *fp;
    uint64_t base;
    int swapped;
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
        disk->fp = fopen(name, "rb");
        free(name);
        disk->slot = slot;
    } else {
        disk->fp = fopen(path, "rb");
    }
    if (!disk->fp) {
        perror(path);
        return -1;
    }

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
        if (i < disk->mapping || chain->blocks[logical])
            goto invalid;
        chain->blocks[logical] = i;
        found++;
    }
    if (found == chain->count)
        return 0;
invalid:
    free(chain->blocks);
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

/* QubIDE directory entries store full QDOS names, including the parent prefix. */
static int walk_directory(struct image *disk, const struct entry *dir,
                          const char *target, struct entry *match, struct entry *parent,
                          int recursive,
                          FILE *out, int short_list)
{
    struct chain chain;
    size_t prefix = strlen(dir->name);
    int result = 0;

    if (dir->length % DIR_SIZE || file_chain(disk, dir, &chain))
        return -1;
    for (uint64_t pos = DIR_SIZE; pos < dir->length; pos += DIR_SIZE) {
        unsigned char bytes[DIR_SIZE];
        struct entry item;
        uint64_t offset = (uint64_t)chain.blocks[pos / disk->block_size] *
                          disk->block_size + pos % disk->block_size;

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
            int printed = short_list ? fprintf(out, "%s\n", name) :
                fprintf(out, "%-36s %8" PRIu32 "%s", name,
                        item.length - DIR_SIZE, item.type == DIRECTORY ? " (dir)" : "");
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
            result = walk_directory(disk, &item, target, match, parent, recursive, out, short_list);
            if (result)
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
    if (strtok(NULL, " \t\r\n") || (out_name && (!*out_name || *out_name == '>')))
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
        puts("QubIDE commands: info, ls, lslr, dump, cd [DIR], pwd, cat FILE, cp FILE > OUTPUT, quit");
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

int qxqub_run(const char *path, const char *single, char *(*read_command)(void))
{
    struct image disk = {0};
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
        if (single || result > 0)
            break;
    }

done:
    free(disk.fat);
    if (disk.fp)
        fclose(disk.fp);
    return status;
}
