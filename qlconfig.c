/*
 * QJUMP CONFIG levels 01 and 02, as described by Config1_txt,
 * MENUCONFIG2_txt, and the mac_config02 assembly macros.
 */
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "qlconfig.h"

enum { STRING = 0, CHARACTER = 2, CODE = 4, SELECT = 6, BYTE = 8, WORD = 10, LONG = 12 };
#define NO_OFFSET SIZE_MAX

struct item {
    size_t block, name, version, value, description, attributes;
    uint32_t id;
    unsigned type, level;
    int callbacks;
};

struct config {
    unsigned char *bytes;
    size_t size, count, capacity;
    struct item *items;
};

static int within(const struct config *cfg, size_t at, size_t size)
{
    return at <= cfg->size && size <= cfg->size - at;
}

static uint32_t number_at(const unsigned char *bytes, unsigned width)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < width; i++)
        value = (value << 8) | bytes[i];
    return value;
}

static void put_number(unsigned char *bytes, unsigned width, uint32_t value)
{
    while (width) {
        bytes[--width] = value;
        value >>= 8;
    }
}

static size_t relative(const struct config *cfg, size_t field)
{
    unsigned raw = number_at(cfg->bytes + field, 2);
    if (!raw)
        return NO_OFFSET;
    if (raw >= 0x8000) {
        size_t back = 0x10000UL - raw;
        return back > field ? NO_OFFSET : field - back;
    }
    return within(cfg, field, raw) ? field + raw : NO_OFFSET;
}

static int string_end(const struct config *cfg, size_t at, size_t *end, int aligned)
{
    if (!within(cfg, at, 2))
        return -1;
    size_t length = number_at(cfg->bytes + at, 2);
    if (aligned)
        length += length & 1;
    if (!within(cfg, at + 2, length))
        return -1;
    *end = at + 2 + length;
    return 0;
}

static int add_item(struct config *cfg, const struct item *item)
{
    if (cfg->count == cfg->capacity) {
        size_t capacity = cfg->capacity ? 2 * cfg->capacity : 32;
        if (capacity > SIZE_MAX / sizeof(*cfg->items))
            return -1;
        struct item *items = realloc(cfg->items, capacity * sizeof(*items));
        if (!items)
            return -1;
        cfg->items = items;
        cfg->capacity = capacity;
    }
    cfg->items[cfg->count++] = *item;
    return 0;
}

static int scan_block(struct config *cfg, size_t block, unsigned level)
{
    struct item item = {.block = block, .name = block + 10, .level = level};
    size_t pos, ignored;
    size_t offset = level == 2 ? 4 : 0;
    size_t saved_count = cfg->count;
    if (string_end(cfg, item.name, &item.version, 1) ||
        string_end(cfg, item.version, &pos, 1))
        return 0;

    while (within(cfg, pos, 2)) {
        unsigned lead = number_at(cfg->bytes + pos, 2);
        if (lead == 0xffff || (level == 1 && lead == 1))
            return 0;
        if (!within(cfg, pos, offset + 12))
            break;
        item.id = offset ? number_at(cfg->bytes + pos, 4) : 0;
        size_t at = pos + offset;
        item.type = cfg->bytes[at];
        item.value = relative(cfg, at + 2);
        item.callbacks = number_at(cfg->bytes + at + 4, 4) != 0;
        item.description = relative(cfg, at + 8);
        item.attributes = relative(cfg, at + 10);
        if ((number_at(cfg->bytes + at + 2, 2) && item.value == NO_OFFSET) ||
            (number_at(cfg->bytes + at + 8, 2) &&
             string_end(cfg, item.description, &ignored, 0)) ||
            (number_at(cfg->bytes + at + 10, 2) && item.attributes == NO_OFFSET))
            break;
        if (add_item(cfg, &item))
            return -1;
        pos += offset + 12;
    }
    /* A literal signature can occur in strings or code. Require a whole table. */
    cfg->count = saved_count;
    return 0;
}

static unsigned scalar_width(unsigned type)
{
    switch (type) {
    case CHARACTER: case CODE: case BYTE:
        return 1;
    case WORD:
        return 2;
    case LONG:
        return 4;
    }
    return 0;
}

static int string_size(const struct config *cfg, const struct item *item, unsigned *max,
                       unsigned *current)
{
    size_t p = item->value;
    if (!within(cfg, p, 4))
        return -1;
    *max = number_at(cfg->bytes + p, 2);
    *current = number_at(cfg->bytes + p + 2, 2);
    return *current <= *max && within(cfg, p + 4, *max) ? 0 : -1;
}

static void print_text(FILE *out, const struct config *cfg, size_t at)
{
    const unsigned char *text = cfg->bytes + at + 2;
    unsigned length = number_at(text - 2, 2);
    for (unsigned i = 0; i < length; i++) {
        unsigned c = text[i];
        if (c >= ' ' && c < 127)
            fputc(c, out);
        else if (c == '\n')
            fputc(' ', out);
        else
            fprintf(out, "\\x%02X", c);
    }
}

struct choices {
    int present, available, selected;
    unsigned char codes[256];
};

/* Validate the full padded choice table before examining or updating statuses. */
static int read_choices(const struct config *cfg, const struct item *item, unsigned wanted,
                        struct choices *choices, FILE *out)
{
    size_t at = item->attributes;
    choices->selected = -1;
    choices->present = choices->available = 0;
    memset(choices->codes, 0, sizeof(choices->codes));
    for (unsigned entries = 0; entries <= 256 && within(cfg, at, 2); entries++) {
        unsigned key = number_at(cfg->bytes + at, 2);
        if (key == 0xffff)
            return entries ? 0 : -1;
        size_t next, text = at + 2;
        unsigned code = key >> 8;
        choices->codes[code] = 1;
        if (string_end(cfg, text, &next, 1))
            return -1;
        unsigned status = 0;
        if (item->type == SELECT) {
            if (!within(cfg, item->value, (size_t)code + 1))
                return -1;
            status = cfg->bytes[item->value + code];
            if ((status & 0x90) == 0x80)
                choices->selected = code;
        }
        if (code == wanted) {
            choices->present = 1;
            choices->available = !(status & 0x10);
        }
        if (out) {
            fprintf(out, "%s%u=", entries ? ", " : " [", code);
            print_text(out, cfg, text);
            if (status & 0x10)
                fputs(" (unavailable)", out);
        }
        at = next;
    }
    return -1;
}

static void list_items(const struct config *cfg, FILE *out)
{
    size_t last_block = NO_OFFSET;
    for (size_t i = 0; i < cfg->count; i++) {
        const struct item *item = &cfg->items[i];
        if (item->block != last_block) {
            fprintf(out, "CONFIG %02u ", item->level);
            print_text(out, cfg, item->name);
            fputc(' ', out);
            print_text(out, cfg, item->version);
            fputc('\n', out);
            last_block = item->block;
        }
        fprintf(out, "  %zu", i + 1);
        if (item->level == 2) {
            unsigned char id[4];
            put_number(id, 4, item->id);
            int printable = 1;
            for (unsigned j = 0; j < 4; j++)
                printable &= id[j] >= '!' && id[j] <= '~' && id[j] != '=';
            if (printable)
                fprintf(out, " [%.*s]", 4, (const char *)id);
            else
                fprintf(out, " [@%08" PRIx32 "]", item->id);
        }
        fputs("  ", out);
        if (item->description != NO_OFFSET)
            print_text(out, cfg, item->description);
        else
            fputs("(no description)", out);
        fputs(" = ", out);
        unsigned width = scalar_width(item->type), max, current;
        struct choices choices;
        if (item->type == STRING && !string_size(cfg, item, &max, &current)) {
            fputc('"', out);
            print_text(out, cfg, item->value + 2);
            fprintf(out, "\" (max %u)", max);
        } else if (width && within(cfg, item->value, width)) {
            uint32_t value = number_at(cfg->bytes + item->value, width);
            if (item->type == CHARACTER && value >= ' ' && value < 127)
                fprintf(out, "'%c' ", (int)value);
            fprintf(out, "%" PRIu32, value);
            if (item->type >= BYTE && within(cfg, item->attributes, 2 * width)) {
                const unsigned char *bounds = cfg->bytes + item->attributes;
                fprintf(out, " [%" PRIu32 "..%" PRIu32 "]",
                        number_at(bounds, width), number_at(bounds + width, width));
            }
        } else if (item->type == SELECT && !read_choices(cfg, item, 256, &choices, NULL)) {
            if (choices.selected < 0)
                fputs("(no selection)", out);
            else
                fprintf(out, "%d", choices.selected);
        } else {
            fputs("(no static value)", out);
        }
        if ((item->type == CODE || item->type == SELECT) &&
            !read_choices(cfg, item, 256, &choices, NULL)) {
            read_choices(cfg, item, 256, &choices, out);
            fputc(']', out);
        }
        if (item->callbacks)
            fputs(" (requires QDOS callbacks)", out);
        fputc('\n', out);
    }
}

static int parse_number(const char *text, unsigned width, uint32_t *value)
{
    char *end;
    int negative = *text == '-';
    if (negative)
        text++;
    int base = 10;
    if (*text == '$') {
        text++;
        base = 16;
    } else if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
        base = 16;
    }
    if (!isxdigit((unsigned char)*text))
        return -1;
    uint32_t max = UINT32_MAX >> ((4 - width) * 8);
    errno = 0;
    unsigned long n = strtoul(text, &end, base);
    if (errno || *end || n > max || (negative && n > (max >> 1) + 1))
        return -1;
    *value = negative ? (0u - (uint32_t)n) & max : (uint32_t)n;
    return 0;
}

static const struct item *find_item(const struct config *cfg, const char *key)
{
    uint32_t id = 0;
    if (*key == '@') {
        if (strlen(key) != 9)
            return NULL;
        for (const char *p = key + 1; *p; p++)
            if (!isxdigit((unsigned char)*p))
                return NULL;
        id = (uint32_t)strtoul(key + 1, NULL, 16);
    } else {
        if (isdigit((unsigned char)*key) && strspn(key, "0123456789") == strlen(key)) {
            unsigned long index = strtoul(key, NULL, 10);
            return index && index <= cfg->count ? &cfg->items[index - 1] : NULL;
        }
        if (strlen(key) != 4)
            return NULL;
        id = number_at((const unsigned char *)key, 4);
    }

    const struct item *found = NULL;
    for (size_t i = 0; i < cfg->count; i++) {
        if (cfg->items[i].level == 2 && cfg->items[i].id == id) {
            if (found)
                return NULL;
            found = &cfg->items[i];
        }
    }
    return found;
}

static int char_allowed(unsigned value, unsigned flags)
{
    if (flags & 0x100)
        return value <= 31;
    if (value < 32 || value == 127)
        return flags & 1;
    if (value >= '0' && value <= '9')
        return flags & 2;
    if (value >= 'a' && value <= 'z')
        return flags & 4;
    if (value >= 'A' && value <= 'Z')
        return flags & 8;
    if (value >= 192 && value <= 199) /* QDOS cursor keys, including shift. */
        return flags & 0x40;
    return flags & 0x10;
}

static int assign_value(struct config *cfg, const struct item *item, const char *text)
{
    size_t at = item->value, attr = item->attributes;
    unsigned width = scalar_width(item->type);
    uint32_t value;

    if (item->type == STRING) {
        unsigned max, current;
        if (string_size(cfg, item, &max, &current))
            return -1;
        int keep_spaces = within(cfg, attr, 2) && (number_at(cfg->bytes + attr, 2) & 1);
        if (!keep_spaces) {
            while (*text == ' ')
                text++;
        }
        size_t len = strlen(text);
        if (!keep_spaces)
            while (len && text[len - 1] == ' ')
                len--;
        if (len > max)
            return -1;
        put_number(cfg->bytes + at + 2, 2, len);
        memcpy(cfg->bytes + at + 4, text, len);
        memset(cfg->bytes + at + 4 + len, 0, max - len);
        return 0;
    }

    if (item->type == SELECT)
        width = 1;
    if (!width || !within(cfg, at, width))
        return -1;

    if (item->type == CHARACTER && text[0] == '^' && text[1] && !text[2] &&
        toupper((unsigned char)text[1]) >= '@' && toupper((unsigned char)text[1]) <= '_') {
        value = toupper((unsigned char)text[1]) - '@';
    } else if (item->type == CHARACTER && text[0] && !text[1] && !isdigit((unsigned char)*text)) {
        value = (unsigned char)*text;
    } else if (parse_number(text, width, &value)) {
        return -1;
    }

    if (item->type == CODE || item->type == SELECT) {
        struct choices options;
        if (read_choices(cfg, item, value, &options, NULL) ||
            !options.present || !options.available)
            return -1;
        if (item->type == SELECT) {
            for (unsigned index = 0; index < 256; index++)
                if (options.codes[index] && index != value &&
                    (cfg->bytes[at + index] & 0x90) == 0x80)
                    cfg->bytes[at + index] = 0;
            at += value;
            value = 0x80;
        }
    } else if (item->type == CHARACTER && attr != NO_OFFSET) {
        if (!within(cfg, attr, 2))
            return -1;
        unsigned flags = number_at(cfg->bytes + attr, 2);
        if ((flags & 0x100) && value >= 0x40 && value <= 0x5f)
            value -= 0x40;
        if (!char_allowed(value, flags))
            return -1;
    } else if (item->type != CHARACTER && attr != NO_OFFSET) {
        if (!within(cfg, attr, 2 * width))
            return -1;
        uint32_t min = number_at(cfg->bytes + attr, width);
        uint32_t max = number_at(cfg->bytes + attr + width, width);
        if (min <= max ? (value < min || value > max) : (value < min && value > max))
            return -1;
    }

    put_number(cfg->bytes + at, width, value);
    return 0;
}

static int edit_config(struct config *cfg, char **settings, FILE *out)
{
    for (size_t at = 0; within(cfg, at, 10); at += 2) {
        if (memcmp(cfg->bytes + at, "<<QCFX>>", 8) || cfg->bytes[at + 8] != '0')
            continue;
        unsigned level = cfg->bytes[at + 9] - '0';
        if ((level == 1 || level == 2) && scan_block(cfg, at, level)) {
            fputs("Cannot allocate CONFIG items\n", stderr);
            return -1;
        }
    }
    if (!cfg->count) {
        fputs("No readable level 01 or 02 CONFIG items found\n", stderr);
        return -1;
    }
    if (!settings[0]) {
        list_items(cfg, out);
        return ferror(out) ? -1 : 0;
    }

    while (*settings) {
        char *key = *settings++;
        char *eq = strchr(key, '=');
        if (!eq || eq == key) {
            fputs("Use config FILE ITEM=VALUE ...\n", stderr);
            return -1;
        }
        *eq++ = '\0';
        const struct item *item = find_item(cfg, key);
        if (!item || item->callbacks) {
            fprintf(stderr, "CONFIG item %s: %s\n", key,
                    item ? "requires QDOS callbacks" : "unknown or ambiguous selector");
            return -1;
        }
        char **end = settings;
        size_t length = strlen(eq);
        while (*end && !strchr(*end, '='))
            length += strlen(*end++) + 1;
        char *value = malloc(length + 1);
        if (!value)
            return -1;
        char *next = value + strlen(eq);
        memcpy(value, eq, next - value);
        while (settings < end) {
            *next++ = ' ';
            size_t n = strlen(*settings);
            memcpy(next, *settings++, n);
            next += n;
        }
        *next = '\0';
        int invalid = assign_value(cfg, item, value);
        free(value);
        if (invalid) {
            fprintf(stderr, "Invalid value or unsupported storage for CONFIG item %s\n", key);
            return -1;
        }
    }
    return 1;
}

static size_t transfer_size(const struct qcfx_extent *extent, int swapped)
{
    return extent->length + (swapped && (extent->length & 1));
}

int qcfx_configure(void *disk, const struct qcfx_extent *extents, size_t count,
                   int swapped, qcfx_io read_data, qcfx_io write_data,
                   qcfx_sync sync_data, char **settings, FILE *out)
{
    struct config cfg = {0};
    unsigned char *old = NULL;
    int status = -1;
    if (settings[0] && !write_data) {
        fputs("CONFIG edits require a writable image (-w or RW)\n", stderr);
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (extents[i].length >= SIZE_MAX - cfg.size)
            return -1;
        cfg.size += extents[i].length;
    }
    cfg.bytes = malloc(cfg.size + 1);
    if (!cfg.bytes)
        goto done;
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        if (read_data(disk, extents[i].offset, cfg.bytes + pos, transfer_size(&extents[i], swapped))) {
            fputs("Cannot read CONFIG file data\n", stderr);
            goto done;
        }
        pos += extents[i].length;
    }
    if (settings[0]) {
        old = malloc(cfg.size + 1);
        if (!old)
            goto done;
        memcpy(old, cfg.bytes, cfg.size + (swapped && (cfg.size & 1)));
    }
    int edit = edit_config(&cfg, settings, out);
    if (edit <= 0) {
        status = edit;
        goto done;
    }

    size_t attempted = 0;
    int changed = 0, failed = 0;
    pos = 0;
    for (size_t i = 0; i < count; i++) {
        if (memcmp(cfg.bytes + pos, old + pos, extents[i].length)) {
            attempted = i + 1;
            changed = 1;
            if (write_data(disk, extents[i].offset, cfg.bytes + pos,
                           transfer_size(&extents[i], swapped))) {
                failed = 1;
                break;
            }
        }
        pos += extents[i].length;
    }
    if (!failed && (!changed || !sync_data(disk))) {
        fputs(changed ? "CONFIG changes saved\n" : "CONFIG values unchanged\n", out);
        status = 0;
        goto done;
    }

    int recovery_failed = 0;
    pos = 0;
    for (size_t i = 0; i < attempted; i++) {
        if (memcmp(cfg.bytes + pos, old + pos, extents[i].length) &&
            write_data(disk, extents[i].offset, old + pos, transfer_size(&extents[i], swapped)))
            recovery_failed = 1;
        pos += extents[i].length;
    }
    if (sync_data(disk))
        recovery_failed = 1;
    fputs(recovery_failed ? "CONFIG save failed and recovery was incomplete\n" :
                           "CONFIG save failed; original data restored\n", stderr);
    if (recovery_failed)
        status = -2;

done:
    free(old);
    free(cfg.items);
    free(cfg.bytes);
    return status;
}
