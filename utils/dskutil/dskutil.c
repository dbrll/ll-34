/*
 * dskutil -- PDP-11 disk filesystem utility.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "image.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define LOGICAL_SIZE RX_LOGICAL_SIZE
#define PAYLOAD      510u
#define DIR_ENTRIES  28u

typedef struct {
    char name[11]; /* 6 chars filename + dot + 3 chars extension, NUL */
    unsigned date, first, blocks, last, status;
    unsigned dir_block, dir_offset, aux[2];
    int contiguous;
} Entry;

typedef struct {
    Image image;
    Entry *files;
    unsigned nfiles, capacity, limit;
    int rt11, unixv6;
    unsigned volume_blocks;
    unsigned char *used;
    unsigned *map_blocks, nmaps, first_ufd, system_end;
} Disk;

static unsigned word(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static void hexdump(const unsigned char *data, size_t size);

static int fail(const char *message)
{
    fprintf(stderr, "dskutil: %s\n", message);
    return -1;
}

static void disk_free(Disk *d)
{
    if (!d) return;
    image_free(&d->image);
    free(d->files);
    free(d->used);
    free(d->map_blocks);
    free(d);
}

static Entry *entry_slot(Disk *d)
{
    if (d->nfiles == d->capacity) {
        unsigned max = d->image.nblocks * DIR_ENTRIES;
        unsigned n = d->capacity ? d->capacity * 2 : 64;
        Entry *entries;
        if (n > max) n = max;
        if (n <= d->capacity) { fail("directory too large"); return NULL; }
        entries = realloc(d->files, (size_t)n * sizeof(*entries));
        if (!entries) { fail("out of memory"); return NULL; }
        d->files = entries;
        d->capacity = n;
    }
    memset(&d->files[d->nfiles], 0, sizeof(*d->files));
    return &d->files[d->nfiles];
}

static int rad50(unsigned w, char *s)
{
    static const char alphabet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ$.%0123456789";
    if (w >= 64000) return -1;
    s[0] = alphabet[w / 1600];
    s[1] = alphabet[w / 40 % 40];
    s[2] = alphabet[w % 40];
    return 0;
}

static int filename(const unsigned char *p, char *name)
{
    char base[7] = {0}, ext[4] = {0};
    size_t n, e;
    if (rad50(word(p), base) || rad50(word(p + 2), base + 3) ||
        rad50(word(p + 4), ext)) return -1;
    n = 6;
    e = 3;
    while (n && base[n - 1] == ' ') --n;
    while (e && ext[e - 1] == ' ') --e;
    if (!n) return -1;
    memcpy(name, base, n);
    if (e) {
        name[n++] = '.';
        memcpy(name + n, ext, e);
        n += e;
    }
    name[n] = '\0';
    return 0;
}

static int check_files(Disk *d)
{
    unsigned i;
    for (i = 0; i < d->nfiles; ++i) {
        const Entry *e = &d->files[i];
        unsigned b = e->first, n, last = 0;
        for (n = 0; n < e->blocks; ++n) {
            if (!b || b >= d->limit || d->used[b]) break;
            d->used[b] = 1;
            last = b;
            b = e->contiguous ? (n + 1 == e->blocks ? 0 : b + 1) : word(d->image.block[b]);
        }
        if (n != e->blocks || b || last != e->last) {
            fprintf(stderr, "dskutil: invalid block chain/extent for %s\n", e->name);
            return -1;
        }
    }
    return 0;
}

static int read_bitmaps(Disk *d, unsigned first, unsigned count, unsigned last,
                        unsigned system_end)
{
    unsigned b = first, n = 0, previous = 0;
    if (!count || count > d->limit) return fail("invalid XXDP bitmap count");
    d->map_blocks = calloc(count, sizeof(*d->map_blocks));
    if (!d->map_blocks) return fail("out of memory");
    d->nmaps = count;
    while (b) {
        const unsigned char *p;
        if (b >= d->limit || d->used[b] || n == count ||
            (system_end && b >= system_end))
            return fail("invalid or cyclic XXDP bitmap chain");
        d->used[b] = 1;
        p = d->image.block[b];
        if (word(p + 2) != n + 1 || word(p + 4) != 60 || word(p + 6) != first)
            return fail("invalid XXDP bitmap header");
        d->map_blocks[n++] = b;
        previous = b;
        b = word(p);
    }
    if (n != count || (last && previous != last) || count * 960 < d->limit)
        return fail("inconsistent XXDP bitmap count");
    return 0;
}

static int read_xxdp_directory(Disk *d)
{
    const unsigned char *mfd1 = d->image.block[1];
    unsigned mfd = word(mfd1), b, i, bitmap, maps, last_map = 0;
    unsigned expected = 0, visited = 0, system_end = 0;
    d->used[0] = d->used[1] = 1;
    if (mfd) {
        const unsigned char *mfd2;
        if (mfd <= 1 || mfd >= d->limit)
            return fail("not a supported XXDP directory (MFD link)");
        mfd2 = d->image.block[mfd];
        b = word(mfd2 + 4);
        maps = word(mfd1 + 2);
        bitmap = word(mfd1 + 4);
        last_map = word(mfd1 + 6);
        if (!maps || !last_map || word(mfd2) != 0 || word(mfd2 + 2) != 0401 ||
            word(mfd2 + 6) != 9 || !b)
            return fail("not a supported XXDP directory (two-block MFD)");
        d->used[mfd] = 1;
    } else {
        /* XXDP single-block MFD: UFD, bitmap, volume and monitor locations. */
        b = word(mfd1 + 2);
        expected = word(mfd1 + 4);
        bitmap = word(mfd1 + 6);
        maps = word(mfd1 + 8);
        d->limit = word(mfd1 + 14);
        system_end = word(mfd1 + 16);
        if (word(mfd1 + 10) != 1 || !b || !expected || !maps ||
            !d->limit || d->limit > d->image.nblocks ||
            system_end < 2 || system_end >= d->limit ||
            expected > system_end || maps > system_end)
            return fail("not a supported XXDP directory (single-block MFD)");
    }
    if (read_bitmaps(d, bitmap, maps, last_map, system_end)) return -1;
    d->first_ufd = b;
    d->system_end = system_end;
    while (b) {
        const unsigned char *p;
        if (b >= d->limit || d->used[b] || (system_end && b >= system_end) ||
            (expected && visited == expected))
            return fail("invalid or cyclic directory chain");
        ++visited;
        d->used[b] = 1;
        p = d->image.block[b];
        for (i = 0; i < DIR_ENTRIES; ++i) {
            const unsigned char *record = p + 2 + i * 18;
            Entry *e;
            unsigned j, date;
            if (!word(record)) continue;
            e = entry_slot(d);
            if (!e) return -1;
            if (filename(record, e->name)) return fail("invalid RADIX-50 filename");
            date = word(record + 6);
            e->date = date & 077777;
            e->dir_block = b;
            e->dir_offset = 2 + i * 18;
            e->aux[0] = word(record + 8);
            e->aux[1] = word(record + 16);
            e->contiguous = !!(date & 0100000);
            e->first = word(record + 10);
            e->blocks = word(record + 12);
            e->last = word(record + 14);
            if (e->blocks > d->limit) return fail("file block count exceeds disk capacity");
            for (j = 0; j < d->nfiles; ++j)
                if (!strcmp(e->name, d->files[j].name))
                    return fail("duplicate filename in directory");
            ++d->nfiles;
        }
        b = word(p);
    }
    if (expected && visited != expected) return fail("inconsistent XXDP directory count");
    for (i = 0; i < system_end; ++i) d->used[i] = 1;
    return check_files(d);
}

static int read_rt11_directory(Disk *d)
{
    unsigned first = word(d->image.block[1] + 468);
    unsigned total, highest, extra, segment = 1, i;
    unsigned char visited[RL02_BLOCKS / 2 + 1] = {0};
    const unsigned char *header;
    d->rt11 = 1;
    if (first < 6 || first > d->limit - 2)
        return fail("invalid RT-11 directory location");
    header = d->image.block[first];
    total = word(header);
    highest = word(header + 4);
    extra = word(header + 6);
    if (!total || total > (d->limit - first) / 2 ||
        !highest || highest > total || extra > 1000 || (extra & 1))
        return fail("invalid RT-11 directory header");
    for (i = 0; i < first + 2 * total; ++i) d->used[i] = 1;
    while (segment) {
        unsigned char buffer[2 * BLOCK_SIZE];
        unsigned block, offset, start, next, ended = 0;
        if (segment > highest || visited[segment])
            return fail("invalid or cyclic RT-11 segment chain");
        visited[segment] = 1;
        block = first + 2 * (segment - 1);
        /* A record can span both blocks of the segment. */
        memcpy(buffer, d->image.block[block], BLOCK_SIZE);
        memcpy(buffer + BLOCK_SIZE, d->image.block[block + 1], BLOCK_SIZE);
        next = word(buffer + 2);
        start = word(buffer + 8);
        if (word(buffer) != total || word(buffer + 6) != extra ||
            start < first + 2 * total)
            return fail("inconsistent RT-11 segment header");
        for (offset = 10; offset + 2 <= sizeof(buffer); offset += 14 + extra) {
            const unsigned char *p = buffer + offset;
            unsigned type = word(p) & 07400;
            unsigned count, j;
            Entry *e;
            if (type == 04000) {
                ended = 1;
                break;
            }
            if (offset + 14 + extra > sizeof(buffer))
                return fail("RT-11 directory record exceeds segment");
            if (type != 01000 && type != 02000 && type != 0400)
                return fail("invalid RT-11 directory entry status");
            count = word(p + 8);
            if (count > 65536u - start)
                return fail("RT-11 extent exceeds 16-bit block range");
            if (type != 01000 && count &&
                (start >= d->limit || count > d->limit - start))
                return fail("RT-11 file data is missing from truncated image");
            if (start + count > d->volume_blocks) d->volume_blocks = start + count;
            for (j = start; j < start + count; ++j) {
                if (d->used[j]) return fail("overlapping RT-11 extents");
                d->used[j] = 1;
            }
            if (type == 02000) {
                e = entry_slot(d);
                if (!e) return -1;
                e->contiguous = 1;
                if (filename(p + 2, e->name))
                    return fail("invalid RT-11 RADIX-50 filename");
                e->date = word(p + 12);
                e->status = word(p);
                e->first = start;
                e->blocks = count;
                e->last = count ? start + count - 1 : 0;
                for (j = 0; j < d->nfiles; ++j)
                    if (!strcmp(e->name, d->files[j].name))
                        return fail("duplicate filename in RT-11 directory");
                ++d->nfiles;
            }
            start += count;
        }
        if (!ended) return fail("missing RT-11 end-of-segment marker");
        segment = next;
    }
    return 0;
}

typedef struct {
    unsigned mode, uid, gid, size, addr[8];
} V6Inode;

static unsigned char *v6_inode_record(const Disk *d, unsigned number)
{
    return d->image.block[2 + (number - 1) / 16] + (number - 1) % 16 * 32;
}

static int v6_inode(const Disk *d, unsigned number, V6Inode *inode)
{
    const unsigned char *p;
    unsigned i;
    if (!number || number > (d->system_end - 2) * 16)
        return fail("invalid UNIX V6 inode number");
    p = v6_inode_record(d, number);
    inode->mode = word(p);
    if (!(inode->mode & 0100000)) return fail("unallocated UNIX V6 inode");
    inode->uid = p[3];
    inode->gid = p[4];
    inode->size = ((unsigned)p[5] << 16) | word(p + 6);
    for (i = 0; i < 8; ++i) inode->addr[i] = word(p + 8 + i * 2);
    return 0;
}

static int read_v6_super(Disk *d)
{
    V6Inode root;
    unsigned isize = word(d->image.block[1]);
    unsigned size = word(d->image.block[1] + 2);
    if (!isize || isize > 4095 || size <= isize + 2 || size > d->limit)
        return fail("invalid or truncated UNIX V6 filesystem");
    d->unixv6 = 1;
    d->limit = size;
    d->system_end = isize + 2;
    if (v6_inode(d, 1, &root)) return -1;
    if ((root.mode & 060000) != 040000) return fail("UNIX V6 root is not a directory");
    return 0;
}

/* V6: eight direct blocks, or seven indirect roots and one double-indirect. */
static int v6_branch(const Disk *d, unsigned block, unsigned level,
                     unsigned char *data, unsigned size, unsigned count,
                     unsigned *index, unsigned char *seen)
{
    unsigned i, span = level == 2 ? 65536u : level == 1 ? 256u : 1u;
    if (!block) {
        unsigned n = count - *index;
        *index += n < span ? n : span;
        return 0;
    }
    if (block < d->system_end || block >= d->limit || seen[block])
        return fail("invalid, shared or cyclic UNIX V6 block pointer");
    seen[block] = 1;
    if (!level) {
        if (data) {
            size_t offset = (size_t)*index * BLOCK_SIZE, remaining = size - offset;
            memcpy(data + offset, d->image.block[block],
                   remaining < BLOCK_SIZE ? remaining : BLOCK_SIZE);
        }
        ++*index;
    } else for (i = 0; i < 256 && *index < count; ++i)
        if (v6_branch(d, word(d->image.block[block] + i * 2), level - 1,
                      data, size, count, index, seen)) return -1;
    return 0;
}

/* Check pointers past EOF too: itrunc frees them. */
static int v6_walk(const Disk *d, const V6Inode *inode, unsigned char *seen,
                   unsigned char *data)
{
    int large = (inode->mode & 010000) != 0;
    unsigned count = (inode->size + BLOCK_SIZE - 1) / BLOCK_SIZE, i, index = 0;
    if (!large && count > 8) return fail("UNIX V6 small inode exceeds eight blocks");
    if (!data) count = large ? (7u + 256u) * 256u : 8u;
    for (i = 0; i < 8 && index < count; ++i) {
        unsigned level = !large ? 0 : i == 7 ? 2 : 1;
        if (v6_branch(d, inode->addr[i], level, data, inode->size,
                      count, &index, seen)) return -1;
    }
    return index == count ? 0 : fail("incomplete UNIX V6 block map");
}

static unsigned char *v6_data(const Disk *d, const V6Inode *inode)
{
    unsigned char *seen = calloc(d->limit, 1);
    unsigned char *data = calloc(inode->size ? inode->size : 1, 1);
    if (!seen || !data) { fail("out of memory"); goto bad; }
    if (v6_walk(d, inode, seen, data)) goto bad;
    free(seen);
    return data;
bad:
    free(seen); free(data);
    return NULL;
}

static unsigned char *v6_directory(const Disk *d, const V6Inode *inode)
{
    unsigned char *data;
    unsigned i, j;
    if ((inode->mode & 060000) != 040000 || inode->size % 16) {
        fail("not a valid UNIX V6 directory"); return NULL;
    }
    data = v6_data(d, inode);
    if (!data) return NULL;
    for (i = 0; i < inode->size; i += 16) {
        V6Inode child;
        if (!word(data + i)) continue;
        if (!data[i + 2] || v6_inode(d, word(data + i), &child)) goto bad;
        for (j = 0; j < 14 && data[i + 2 + j]; ++j)
            if (data[i + 2 + j] == '/' || data[i + 2 + j] < 32 || data[i + 2 + j] > 126)
                goto bad;
    }
    return data;
bad:
    free(data);
    fail("invalid UNIX V6 directory entry");
    return NULL;
}

static int v6_lookup(const Disk *d, const char *path, unsigned *number, V6Inode *inode)
{
    *number = 1;
    if (v6_inode(d, *number, inode)) return -1;
    while (*path) {
        const char *start;
        size_t n;
        unsigned char *data;
        unsigned i, found = 0;
        while (*path == '/') ++path;
        if (!*path) {
            if ((inode->mode & 060000) != 040000) return fail("UNIX V6 path is not a directory");
            break;
        }
        start = path;
        while (*path && *path != '/') ++path;
        n = (size_t)(path - start);
        if (n > 14) return fail("UNIX V6 path component exceeds 14 characters");
        data = v6_directory(d, inode);
        if (!data) return -1;
        for (i = 0; i < inode->size; i += 16) {
            if (word(data + i) && !memcmp(data + i + 2, start, n) &&
                (n == 14 || !data[i + 2 + n])) { found = word(data + i); break; }
        }
        free(data);
        if (!found) return fail("UNIX V6 path not found (names are case-sensitive)");
        *number = found;
        if (v6_inode(d, found, inode)) return -1;
    }
    return 0;
}

static void v6_list_entry(unsigned number, const V6Inode *inode, const char *name)
{
    int directory = (inode->mode & 060000) == 040000;
    size_t n = strlen(name) + (directory ? 1u : 0u);
    printf("%s%s%*s %5u  %06o  %8u  %3u %3u\n", name, directory ? "/" : "",
           n < 15 ? 15 - (int)n : 1, "", number,
           inode->mode, inode->size, inode->uid, inode->gid);
}

static int v6_command(const Disk *d, const char *path, int listing, int raw)
{
    V6Inode inode;
    unsigned number, i;
    unsigned char *data;
    if (v6_lookup(d, path ? path : "/", &number, &inode)) return -1;
    if (listing) {
        if ((inode.mode & 060000) != 040000) {
            puts("Name             Inode  Mode       Bytes  UID GID");
            v6_list_entry(number, &inode, path);
            return 0;
        }
        data = v6_directory(d, &inode);
        if (!data) return -1;
        puts("Name             Inode  Mode       Bytes  UID GID");
        for (i = 0; i < inode.size; i += 16) {
            V6Inode child;
            char name[15] = {0};
            unsigned child_number = word(data + i);
            if (!child_number) continue;
            memcpy(name, data + i + 2, 14);
            if (v6_inode(d, child_number, &child)) { free(data); return -1; }
            v6_list_entry(child_number, &child, name);
        }
        free(data);
        return 0;
    }
    if (inode.mode & 060000) return fail("UNIX V6 cat requires a regular file, not a directory/device");
    data = v6_data(d, &inode);
    if (!data) return -1;
    if (raw) {
#ifdef _WIN32
        if (_setmode(_fileno(stdout), _O_BINARY) == -1) { free(data); return fail("cannot set binary stdout"); }
#endif
        if (fwrite(data, 1, inode.size, stdout) != inode.size) {
            free(data); return fail("cannot write stdout");
        }
    } else hexdump(data, inode.size);
    free(data);
    return 0;
}

static int read_directory(Disk *d)
{
    d->limit = d->image.nblocks;
    d->rt11 = !memcmp(d->image.block[1] + 496, "DECRT11A", 8);
    /* V6 has no magic word. Look for an allocated directory inode at #1
     * and plausible superblock fields before selecting its reader. */
    if (!d->rt11 && d->image.nblocks > 2 && (word(d->image.block[2]) & 0140000) == 0140000 &&
        word(d->image.block[1]) &&
        word(d->image.block[1] + 2) > word(d->image.block[1]) + 2 &&
        word(d->image.block[1] + 4) <= 100 && word(d->image.block[1] + 206) <= 100)
        return read_v6_super(d);
    d->used = calloc(d->rt11 ? 65536u : d->limit, 1);
    if (!d->used) return fail("out of memory");
    return d->rt11 ? read_rt11_directory(d) : read_xxdp_directory(d);
}

static unsigned leap(unsigned y)
{
    return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
}

static void date_string(unsigned date, int rt11, char *out)
{
    static const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    static const char *months[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                   "Jul","Aug","Sep","Oct","Nov","Dec"};
    unsigned y = 1970 + date / 1000, day = date % 1000, m;
    strcpy(out, "-----------");
    if (rt11) {
        /* V3: month/day/year since 1972. Later RT-11 adds two age bits,
         * each worth 32 years, without changing the directory entry size.
         */
        y = 1972 + (date & 31) + 32 * (date >> 14);
        m = (date >> 10) & 15;
        day = (date >> 5) & 31;
        if (!m || m > 12 || !day) return;
        --m;
        if (day > days[m] + (m == 1 && leap(y))) return;
    } else {
        if (!day || day > 365u + leap(y)) return;
        for (m = 0; m < 12; ++m) {
            unsigned n = days[m] + (m == 1 && leap(y));
            if (day <= n) break;
            day -= n;
        }
    }
    snprintf(out, 12, "%02u-%s-%04u", day, months[m], y);
}

static void list(const Disk *d)
{
    unsigned i, total = 0;
    unsigned payload = d->rt11 ? BLOCK_SIZE : PAYLOAD;
    puts("Name        Blocks   Bytes*  Date         First  Last");
    for (i = 0; i < d->nfiles; ++i) {
        const Entry *e = &d->files[i];
        char date[12];
        date_string(e->date, d->rt11, date);
        printf("%-10s  %6u  %7u  %s  %5u  %4u\n", e->name, e->blocks,
               e->blocks * (e->contiguous ? BLOCK_SIZE : PAYLOAD), date, e->first, e->last);
        total += e->blocks;
    }
    printf("%u files, %u blocks\n", d->nfiles, total);
    if (d->rt11)
        printf("* %u payload bytes/block; includes final-block padding. Numbers are decimal.\n", payload);
    else
        puts("* 510 payload bytes/block (512 for contiguous files); includes padding. Numbers are decimal.");
}

static int same_name(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char c = (unsigned char)*b++;
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if ((unsigned char)*a++ != c) return 0;
    }
    return *a == *b;
}

static void hexdump(const unsigned char *data, size_t size)
{
    size_t offset, k;
    for (offset = 0; offset < size; offset += 16) {
        size_t n = size - offset;
        if (n > 16) n = 16;
        printf("%08lx  ", (unsigned long)offset);
        for (k = 0; k < 16; ++k) {
            if (k < n) printf("%02x ", (unsigned)data[offset + k]);
            else fputs("   ", stdout);
            if (k == 7) putchar(' ');
        }
        fputs(" |", stdout);
        for (k = 0; k < n; ++k) {
            unsigned c = data[offset + k];
            putchar(c >= 32 && c <= 126 ? (int)c : '.');
        }
        puts("|");
    }
    printf("%08lx\n", (unsigned long)size);
}

static unsigned char *file_data(const Disk *d, const Entry *e, size_t *size)
{
    unsigned char *data;
    unsigned b = e->first, n;
    unsigned payload = e->contiguous ? BLOCK_SIZE : PAYLOAD;
    *size = (size_t)e->blocks * payload;
    data = malloc(*size ? *size : 1);
    if (!data) { fail("out of memory"); return NULL; }
    for (n = 0; n < e->blocks; ++n) {
        memcpy(data + (size_t)n * payload, d->image.block[b] + (e->contiguous ? 0 : 2), payload);
        b = e->contiguous ? b + 1 : word(d->image.block[b]);
    }
    return data;
}

static int cat_file(const Disk *d, const char *name, int raw)
{
    unsigned i;
    for (i = 0; i < d->nfiles; ++i) {
        const Entry *e = &d->files[i];
        unsigned char *data;
        size_t size;
        if (!same_name(e->name, name)) continue;
        data = file_data(d, e, &size);
        if (!data) return -1;
        if (raw) {
#ifdef _WIN32
            if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
                free(data);
                return fail("cannot set binary output mode");
            }
#endif
            if (fwrite(data, 1, size, stdout) != size) {
                free(data);
                return fail("cannot write stdout");
            }
        } else {
            hexdump(data, size);
        }
        free(data);
        return 0;
    }
    fprintf(stderr, "dskutil: file not found: %s\n", name);
    return -1;
}

typedef struct {
    unsigned first, total, extra, stride, per_segment, n, capacity;
    unsigned char *records;
} WriteDir;

static void putword(unsigned char *p, unsigned value)
{
    p[0] = (unsigned char)value;
    p[1] = (unsigned char)(value >> 8);
}

static unsigned char *record_at(const WriteDir *w, unsigned i)
{
    return w->records + (size_t)i * w->stride;
}

static int open_write_directory(const Disk *d, WriteDir *w)
{
    unsigned segment = 1, cursor;
    const unsigned char *header;
    if (!d->rt11) return fail("writing is supported only for RT-11 images");
    w->first = word(d->image.block[1] + 468);
    header = d->image.block[w->first];
    w->total = word(header);
    w->extra = word(header + 6);
    w->stride = 14 + w->extra;
    w->per_segment = (2 * BLOCK_SIZE - 12) / w->stride;
    if (!w->per_segment) return fail("RT-11 directory entries are too large for writing");
    w->capacity = w->total * w->per_segment + 2;
    w->records = calloc(w->capacity, w->stride);
    if (!w->records) return fail("out of memory");
    cursor = w->first + 2 * w->total;

    while (segment) {
        unsigned char buffer[2 * BLOCK_SIZE];
        unsigned block = w->first + 2 * (segment - 1), offset;
        memcpy(buffer, d->image.block[block], BLOCK_SIZE);
        memcpy(buffer + BLOCK_SIZE, d->image.block[block + 1], BLOCK_SIZE);
        if (word(buffer + 8) != cursor)
            return fail("writing requires a complete, ordered RT-11 allocation map");
        for (offset = 10; offset + 2 <= sizeof(buffer); offset += w->stride) {
            const unsigned char *p = buffer + offset;
            unsigned status = word(p), type = status & 07400;
            if (type == 04000) break;
            if (type == 0400)
                return fail("tentative file present; close files and dismount before writing");
            if (status & ~(0140000u | 07400u))
                return fail("RT-11 entry has unsupported attributes (e.g. prefix blocks)");
            if (w->n >= w->capacity - 2)
                return fail("directory too large for writing");
            memcpy(record_at(w, w->n++), p, w->stride);
            cursor += word(p + 8);
        }
        segment = word(buffer + 2);
    }
    if (cursor != RX_BLOCKS)
        return fail("writing requires allocation coverage through the end of the disk");
    return 0;
}

static void make_free(unsigned char *p, unsigned stride, unsigned blocks)
{
    memset(p, 0, stride);
    putword(p, 01000);
    putword(p + 8, blocks);
}

static void merge_free(WriteDir *w)
{
    unsigned i, n = 0;
    for (i = 0; i < w->n; ++i) {
        unsigned char *p = record_at(w, i);
        if ((word(p) & 07400) == 01000) {
            unsigned count = word(p + 8);
            if (!count) continue;
            if (n && (word(record_at(w, n - 1)) & 07400) == 01000) {
                unsigned char *previous = record_at(w, n - 1);
                make_free(previous, w->stride, word(previous + 8) + count);
                continue;
            }
            make_free(p, w->stride, count);
        }
        if (i != n) memmove(record_at(w, n), p, w->stride);
        ++n;
    }
    w->n = n;
}

static int encode_name(const char *name, unsigned char *out)
{
    static const char alphabet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ$%0123456789";
    char padded[10] = "         ";
    unsigned n = 0, ext = 0, dotted = 0, i;
    if (!*name) return fail("empty filename");
    while (*name) {
        unsigned char c = (unsigned char)*name++;
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c == '.') {
            if (dotted || !n) return fail("use a six-character name and three-character extension");
            dotted = 1;
            continue;
        }
        if (c == ' ' || !strchr(alphabet, c))
            return fail("filename must use RADIX-50 characters (no paths or wildcards)");
        if ((!dotted && n == 6) || (dotted && ext == 3))
            return fail("filename exceeds 6.3 characters");
        if (dotted) padded[6 + ext++] = (char)c;
        else padded[n++] = (char)c;
    }
    if (!n || (dotted && !ext)) return fail("invalid filename");
    for (i = 0; i < 3; ++i) {
        static const char radix[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ$.%0123456789";
        unsigned j, value = 0;
        for (j = 0; j < 3; ++j)
            value = value * 40 + (unsigned)(strchr(radix, padded[i * 3 + j]) - radix);
        putword(out + 2 * i, value);
    }
    return 0;
}

static int xxdp_allocated(const Disk *d, unsigned b)
{
    unsigned map = d->map_blocks[b / 960];
    return !!(d->image.block[map][8 + (b % 960) / 8] & (1u << (b % 8)));
}

static void xxdp_allocate(Disk *d, unsigned b, int allocated)
{
    unsigned map = d->map_blocks[b / 960];
    unsigned char *p = &d->image.block[map][8 + (b % 960) / 8];
    unsigned mask = 1u << (b % 8);
    *p = (unsigned char)(allocated ? *p | mask : *p & ~mask);
}

static int xxdp_allocation_ok(const Disk *d)
{
    unsigned b;
    for (b = 0; b < d->limit; ++b)
        if (d->used[b] && !xxdp_allocated(d, b))
            return fail("XXDP bitmap marks a file or metadata block free");
    return 0;
}

static int insert_xxdp(Disk *d, const char *name, const unsigned char *data,
                       size_t length, unsigned date, const Entry *source, int replace)
{
    unsigned char encoded[6], *record = NULL;
    const Entry *old = NULL;
    unsigned selected[RX_BLOCKS];
    unsigned payload = source && source->contiguous ? BLOCK_SIZE : PAYLOAD;
    unsigned needed, floor = d->system_end ? d->system_end : 40;
    unsigned b, n, i, count = 0;
    if (encode_name(name, encoded) || xxdp_allocation_ok(d)) return -1;
    if (length > (size_t)d->limit * payload) return fail("file exceeds XXDP volume capacity");
    needed = (unsigned)((length + payload - 1) / payload);
    if (floor >= d->limit) return fail("unsupported XXDP system area");
    for (b = 0; b < floor; ++b)
        if (!xxdp_allocated(d, b)) return fail("XXDP system/boot block is not reserved in the bitmap");
    for (i = 0; i < d->nfiles; ++i) {
        const Entry *e = &d->files[i];
        b = e->first;
        for (n = 0; n < e->blocks; ++n) {
            if (b < floor) return fail("XXDP directory file overlaps the reserved system area");
            b = e->contiguous ? b + 1 : word(d->image.block[b]);
        }
        if (!memcmp(d->image.block[e->dir_block] + e->dir_offset, encoded, 6)) old = e;
    }
    if (old) {
        if (!replace) return fail("file already exists; use --replace explicitly");
        record = d->image.block[old->dir_block] + old->dir_offset;
    } else {
        for (b = d->first_ufd; b && !record; b = word(d->image.block[b])) {
            for (i = 0; i < DIR_ENTRIES; ++i) {
                unsigned char *p = d->image.block[b] + 2 + i * 18;
                if (!word(p)) { record = p; break; }
            }
        }
        if (!record) return fail("XXDP directory is full (no free entry)");
    }
    if (old) {
        b = old->first;
        for (n = 0; n < old->blocks; ++n) {
            unsigned next = old->contiguous ? b + 1 : word(d->image.block[b]);
            xxdp_allocate(d, b, 0);
            b = next;
        }
    }
    for (b = floor; b < d->limit && count < needed; ++b) {
        if (xxdp_allocated(d, b)) {
            if (payload == BLOCK_SIZE) count = 0;
        } else selected[count++] = b;
    }
    if (count != needed) return fail(payload == BLOCK_SIZE ?
        "no sufficiently large contiguous XXDP extent" : "not enough free XXDP blocks");
    for (n = 0; n < needed; ++n) {
        size_t offset = (size_t)n * payload;
        size_t bytes = length - offset;
        unsigned char *p = d->image.block[selected[n]];
        if (bytes > payload) bytes = payload;
        memset(p, 0, BLOCK_SIZE);
        if (payload == PAYLOAD) putword(p, n + 1 < needed ? selected[n + 1] : 0);
        memcpy(p + (payload == PAYLOAD ? 2 : 0), data + offset, bytes);
        xxdp_allocate(d, selected[n], 1);
    }
    memset(record, 0, 18);
    memcpy(record, encoded, 6);
    putword(record + 6, date | (payload == BLOCK_SIZE ? 0100000u : 0));
    if (source) {
        putword(record + 8, source->aux[0]);
        putword(record + 16, source->aux[1]);
    }
    putword(record + 10, needed ? selected[0] : 0);
    putword(record + 12, needed);
    putword(record + 14, needed ? selected[needed - 1] : 0);
    return 0;
}

static int parse_date(const char *s, int rt11, unsigned *date)
{
    unsigned y = 0, m = 0, day = 0, i;
    static const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (strlen(s) != 10 || s[4] != '-' || s[7] != '-')
        return fail("date must be YYYY-MM-DD");
    for (i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) continue;
        if (s[i] < '0' || s[i] > '9') return fail("invalid date");
        if (i < 4) y = y * 10 + (unsigned)(s[i] - '0');
        else if (i < 7) m = m * 10 + (unsigned)(s[i] - '0');
        else day = day * 10 + (unsigned)(s[i] - '0');
    }
    if (!m || m > 12 || !day || day > days[m - 1] + (m == 2 && leap(y)))
        return fail("invalid calendar date");
    if (rt11) {
        if (y < 1972 || y > 2003) return fail("RT-11 V3-compatible dates require 1972..2003");
        *date = (m << 10) | (day << 5) | (y - 1972);
    } else {
        if (y < 1970 || y > 2002) return fail("XXDP dates require 1970..2002");
        for (i = 0; i + 1 < m; ++i) day += days[i] + (i == 1 && leap(y));
        *date = (y - 1970) * 1000 + day;
    }
    return 0;
}

static int host_file(const char *path, int text, size_t limit, unsigned char **out, size_t *length)
{
    FILE *f = fopen(path, "rb");
    unsigned char *input, *data;
    size_t size, i, n = 0;
    int error;
    if (!f) { perror(path); return -1; }
    input = malloc(limit + 1);
    if (!input) { fclose(f); return fail("out of memory"); }
    size = fread(input, 1, limit + 1, f);
    error = ferror(f);
    if (fclose(f) != 0) error = 1;
    if (error || size > limit) {
        free(input);
        return fail("host file unreadable or exceeds the file size limit");
    }
    if (!text) { *out = input; *length = size; return 0; }
    data = malloc(limit + 1);
    if (!data) { free(input); return fail("out of memory"); }
    for (i = 0; i < size; ++i) {
        unsigned c = input[i];
        if (text) {
            if (c != '\t' && c != '\r' && c != '\n' && c != '\f' &&
                (c < 32 || c > 126)) {
                free(input); free(data);
                return fail("--text requires ASCII (TAB/CR/LF/FF allowed); no UTF-8 or NUL bytes");
            }
            if (c == '\r' || c == '\n') {
                if (c == '\r' && i + 1 < size && input[i + 1] == '\n') ++i;
                if (n + 2 > LOGICAL_SIZE) break;
                data[n++] = '\r'; data[n++] = '\n';
                continue;
            }
        }
        if (n == LOGICAL_SIZE) break;
        data[n++] = (unsigned char)c;
    }
    if (i != size || (text && n && data[n - 1] != '\n' && n + 2 > LOGICAL_SIZE)) {
        free(input); free(data);
        return fail("converted text is too large for RX01");
    }
    if (text && n && data[n - 1] != '\n') {
        data[n++] = '\r'; data[n++] = '\n';
    }
    free(input);
    *out = data;
    *length = n;
    return 0;
}

static int insert_file(Disk *d, const char *name, const unsigned char *data,
                       size_t length, unsigned date, unsigned status, int replace)
{
    WriteDir w = {0};
    unsigned char encoded[6];
    unsigned i, needed = (unsigned)((length + BLOCK_SIZE - 1) / BLOCK_SIZE);
    unsigned chosen = 0, start, allocated, segments, cursor, index;
    int found = 0, result = -1;
    if (encode_name(name, encoded)) return -1;
    if (open_write_directory(d, &w)) goto done;
    for (i = 0; i < w.n; ++i) {
        unsigned char *p = record_at(&w, i);
        if ((word(p) & 07400) == 02000 && !memcmp(p + 2, encoded, 6)) {
            if (!replace) { fail("file already exists; use --replace explicitly"); goto done; }
            if (word(p) & 0140000) { fail("cannot replace a protected/read-only file"); goto done; }
            make_free(p, w.stride, word(p + 8));
        }
    }
    merge_free(&w);
    start = w.first + 2 * w.total;
    if (!needed) {
        /* Preserve a zero-block source file exactly, even on a full disk. */
        memmove(record_at(&w, 1), record_at(&w, 0), (size_t)w.n * w.stride);
        ++w.n;
        allocated = 0;
    } else {
        for (i = 0; i < w.n; ++i) {
            unsigned char *p = record_at(&w, i);
            unsigned count = word(p + 8);
            if ((word(p) & 07400) == 01000 && count >= needed) {
                chosen = i;
                found = 1;
                break;
            }
            start += count;
        }
        if (!found) { fail("no sufficiently large contiguous free extent (squeeze may be needed)"); goto done; }
        allocated = word(record_at(&w, chosen) + 8);
    }
    if (allocated > needed) {
        memmove(record_at(&w, chosen + 2), record_at(&w, chosen + 1),
                (size_t)(w.n - chosen - 1) * w.stride);
        make_free(record_at(&w, chosen + 1), w.stride, allocated - needed);
        ++w.n;
    }
    {
        unsigned char *p = record_at(&w, chosen);
        memset(p, 0, w.stride);
        putword(p, 02000 | (status & 0140000));
        memcpy(p + 2, encoded, 6);
        putword(p + 8, needed);
        putword(p + 12, date);
    }
    segments = (w.n + w.per_segment - 1) / w.per_segment;
    if (segments > w.total) { fail("RT-11 directory is full (no reserved segment available)"); goto done; }
    /* Repack only directory entries, never move unrelated file data. */
    cursor = w.first + 2 * w.total;
    index = 0;
    for (i = 0; i < segments; ++i) {
        unsigned char buffer[2 * BLOCK_SIZE] = {0};
        unsigned count = 0, block = w.first + 2 * i;
        putword(buffer, w.total);
        putword(buffer + 2, i + 1 < segments ? i + 2 : 0);
        putword(buffer + 4, segments);
        putword(buffer + 6, w.extra);
        putword(buffer + 8, cursor);
        while (index < w.n && count < w.per_segment) {
            const unsigned char *p = record_at(&w, index++);
            memcpy(buffer + 10 + count++ * w.stride, p, w.stride);
            cursor += word(p + 8);
        }
        putword(buffer + 10 + count * w.stride, 04000);
        memcpy(d->image.block[block], buffer, BLOCK_SIZE);
        memcpy(d->image.block[block + 1], buffer + BLOCK_SIZE, BLOCK_SIZE);
    }
    for (i = 0; i < needed; ++i) {
        size_t offset = (size_t)i * BLOCK_SIZE;
        size_t count = offset < length ? length - offset : 0;
        if (count > BLOCK_SIZE) count = BLOCK_SIZE;
        memset(d->image.block[start + i], 0, BLOCK_SIZE);
        if (count) memcpy(d->image.block[start + i], data + offset, count);
    }
    result = 0;
done:
    free(w.records);
    return result;
}

static int v6_allocation(const Disk *d, unsigned char *available)
{
    const unsigned char *stack = d->image.block[1] + 4;
    unsigned char *seen;
    unsigned n, b, i;
    int result = -1;
    memset(available, 0, d->limit);
    for (;;) {
        n = word(stack);
        if (n > 100) return fail("invalid UNIX V6 free-block count");
        if (!n) break;
        for (i = n; i; --i) {
            b = word(stack + i * 2);
            if (!b && i == 1) break; /* end sentinel */
            if (b < d->system_end || b >= d->limit || available[b])
                return fail("invalid or duplicate UNIX V6 free block");
            available[b] = 1;
        }
        b = word(stack + 2);
        if (!b) break;
        stack = d->image.block[b];
    }
    seen = calloc(d->limit, 1);
    if (!seen) return fail("out of memory");
    for (i = 1; i <= (d->system_end - 2) * 16; ++i) {
        V6Inode inode;
        unsigned mode = word(v6_inode_record(d, i));
        if (!(mode & 0100000) || (mode & 020000)) continue; /* device addresses aren't blocks */
        if (v6_inode(d, i, &inode) || v6_walk(d, &inode, seen, NULL)) goto done;
    }
    for (b = d->system_end; b < d->limit; ++b)
        if (available[b] && seen[b]) {
            fail("UNIX V6 free list contains a block referenced by an inode"); goto done;
        }
    result = 0;
done:
    free(seen);
    return result;
}

static int v6_release(const Disk *d, const V6Inode *inode, unsigned char *available)
{
    unsigned char *blocks = calloc(d->limit, 1);
    unsigned i;
    int result;
    if (!blocks) return fail("out of memory");
    result = v6_walk(d, inode, blocks, NULL);
    if (!result)
        for (i = d->system_end; i < d->limit; ++i) available[i] |= blocks[i];
    free(blocks);
    return result;
}

static unsigned v6_reserve(Disk *d, unsigned char *available, unsigned *cursor,
                           unsigned char *pointer)
{
    unsigned b = word(pointer);
    if (b) return b;
    while (*cursor < d->limit && !available[*cursor]) ++*cursor;
    if (*cursor == d->limit) return 0;
    b = (*cursor)++;
    available[b] = 0;
    memset(d->image.block[b], 0, BLOCK_SIZE);
    putword(pointer, b);
    return b;
}

static void v6_timestamp(unsigned char *p, uint32_t now)
{
    /* PDP-11 V6 stores the high 16-bit word first. */
    putword(p, now >> 16);
    putword(p + 2, now & 65535u);
}

static int v6_store(Disk *d, unsigned char *available, unsigned *cursor,
                    unsigned char *record, const unsigned char *data, size_t size,
                    uint32_t now)
{
    unsigned n;
    int large = size > 8 * BLOCK_SIZE;
    memset(record + 8, 0, 16);
    for (n = 0; (size_t)n * BLOCK_SIZE < size; ++n) {
        size_t offset = (size_t)n * BLOCK_SIZE, count = size - offset;
        unsigned b;
        unsigned char *pointer;
        if (count > BLOCK_SIZE) count = BLOCK_SIZE;
        if (!large) pointer = record + 8 + n * 2;
        else {
            if (n < 7 * 256) pointer = record + 8 + (n / 256) * 2;
            else {
                b = v6_reserve(d, available, cursor, record + 8 + 7 * 2);
                if (!b) return fail("not enough free UNIX V6 blocks");
                pointer = d->image.block[b] + (n / 256 - 7) * 2;
            }
            b = v6_reserve(d, available, cursor, pointer);
            if (!b) return fail("not enough free UNIX V6 blocks");
            pointer = d->image.block[b] + (n % 256) * 2;
        }
        b = v6_reserve(d, available, cursor, pointer);
        if (!b) return fail("not enough free UNIX V6 blocks");
        memcpy(d->image.block[b], data + offset, count);
    }
    putword(record, (word(record) & ~010000u) | (large ? 010000u : 0));
    record[5] = (unsigned char)(size >> 16);
    putword(record + 6, (unsigned)size & 65535u);
    v6_timestamp(record + 28, now);
    return 0;
}

static void v6_save_free(Disk *d, const unsigned char *available, uint32_t now)
{
    unsigned char stack[202] = {0};
    unsigned count = 1, b = d->limit; /* stack starts with the zero sentinel */
    unsigned char *super = d->image.block[1];
    while (b-- > d->system_end) {
        if (!available[b]) continue;
        if (count == 100) {
            putword(stack, count);
            memcpy(d->image.block[b], stack, sizeof(stack));
            memset(stack, 0, sizeof(stack));
            count = 0;
        }
        putword(stack + 2 + count++ * 2, b);
    }
    putword(stack, count);
    memcpy(super + 4, stack, sizeof(stack));
    /* Invalidate the free-inode cache: V6 ialloc refills it by scanning. */
    memset(super + 206, 0, 202);
    v6_timestamp(super + 412, now);
}

static int v6_insert(Disk *d, const char *path, const unsigned char *data,
                     size_t length, int replace, unsigned mode, const char *output)
{
    int make_dir = (mode & 040000) != 0;
    const char *end = path + strlen(path), *name;
    size_t n, prefix;
    char *parent = NULL;
    unsigned char *directory = NULL, *available = NULL, *record, *parent_record;
    unsigned char dots[32] = {0};
    unsigned parent_number, number = 0, slot, i, cursor = d->system_end;
    V6Inode dir, old;
    int result = -1;
    time_t clock = time(NULL);
    uint32_t now = clock != (time_t)-1 && (uintmax_t)clock <= UINT32_MAX ? (uint32_t)clock : 0;
    if (make_dir) while (end > path && end[-1] == '/') --end;
    name = end;
    while (name > path && name[-1] != '/') --name;
    n = (size_t)(end - name);
    prefix = (size_t)(name - path);
    if (!n || n > 14 || (n == 1 && name[0] == '.') || (n == 2 && !memcmp(name, "..", 2)))
        return fail("invalid UNIX V6 file name");
    for (i = 0; i < n; ++i)
        if ((unsigned char)name[i] < 32 || (unsigned char)name[i] > 126)
            return fail("UNIX V6 file names require printable ASCII");
    if (length > 0xffffffu) return fail("file exceeds the UNIX V6 inode size limit");
    parent = malloc(prefix + 1);
    available = malloc(d->limit);
    if (!parent || !available) { fail("out of memory"); goto done; }
    memcpy(parent, path, prefix);
    parent[prefix] = '\0';
    if (v6_lookup(d, parent, &parent_number, &dir)) goto done;
    directory = v6_directory(d, &dir);
    if (!directory || v6_allocation(d, available)) goto done;
    parent_record = v6_inode_record(d, parent_number);
    slot = dir.size;
    for (i = 0; i < dir.size; i += 16) {
        unsigned child = word(directory + i);
        if (!child) { if (slot == dir.size) slot = i; }
        else if (!memcmp(directory + i + 2, name, n) && (n == 14 || !directory[i + 2 + n])) {
            if (number) { fail("duplicate UNIX V6 directory name"); goto done; }
            number = child;
        }
    }
    if (number) {
        if (make_dir) { fail("UNIX V6 path already exists"); goto done; }
        if (!replace) { fail("file already exists; use --replace explicitly"); goto done; }
        if (v6_inode(d, number, &old)) goto done;
        record = v6_inode_record(d, number);
        if ((old.mode & 060000) || record[2] != 1) {
            fail("cannot replace a UNIX V6 directory, device or multiply linked file"); goto done;
        }
        if (v6_release(d, &old, available)) goto done;
        putword(record, 0100000 | (old.mode & 0777));
        if (v6_store(d, available, &cursor, record, data, length, now)) goto done;
    } else {
        unsigned max = (d->system_end - 2) * 16;
        for (number = 2; number <= max; ++number)
            if (!word(v6_inode_record(d, number))) break;
        if (number > max) { fail("no free UNIX V6 inode"); goto done; }
        if (make_dir && (parent_record[2] < 2 || parent_record[2] >= 127)) {
            fail("UNIX V6 parent directory has an invalid or full link count"); goto done;
        }
        if (slot == dir.size) {
            unsigned char *grown;
            if (dir.size > 0xffffffu - 16) { fail("UNIX V6 directory is full"); goto done; }
            grown = realloc(directory, dir.size + 16);
            if (!grown) { fail("out of memory"); goto done; }
            directory = grown;
        }
        if (v6_release(d, &dir, available)) goto done;
        memset(directory + slot, 0, 16);
        putword(directory + slot, number);
        memcpy(directory + slot + 2, name, n);
        if (v6_store(d, available, &cursor, parent_record, directory,
                     slot == dir.size ? dir.size + 16 : dir.size, now)) goto done;
        record = v6_inode_record(d, number);
        memset(record, 0, 32);
        putword(record, 0100000 | mode);
        record[2] = make_dir ? 2 : 1;
        v6_timestamp(record + 24, now);
        if (make_dir) {
            putword(dots, number);
            dots[2] = '.';
            putword(dots + 16, parent_number);
            dots[18] = dots[19] = '.';
            data = dots;
            length = sizeof(dots);
        }
        if (v6_store(d, available, &cursor, record, data, length, now)) goto done;
        if (make_dir) ++parent_record[2];
    }
    v6_save_free(d, available, now);
    if (v6_allocation(d, available)) goto done;
    result = image_save(&d->image, output);
done:
    free(parent); free(directory); free(available);
    return result;
}

static int save_image(const Disk *d, const char *path)
{
    Disk *check = calloc(1, sizeof(*check));
    int error;
    if (!check) return fail("out of memory");
    error = image_clone(&check->image, &d->image);
    if (!error) error = read_directory(check);
    if (!error && !check->rt11) error = xxdp_allocation_ok(check);
    disk_free(check);
    return error ? -1 : image_save(&d->image, path);
}

static int write_command(int argc, char **argv, int copying)
{
    const char *args[3], *output = NULL, *date_arg = NULL;
    unsigned n = 0, date = 0, status = 02000;
    int i, text = 0, replace = 0, result = -1, options = 1;
    Disk *d = NULL, *source = NULL;
    const Entry *e = NULL;
    unsigned char *data = NULL;
    size_t length = 0;
    for (i = 2; i < argc; ++i) {
        const char *arg = argv[i];
        if (options && !strcmp(arg, "--")) options = 0;
        else if (options && !strcmp(arg, "--output") && !output && i + 1 < argc) output = argv[++i];
        else if (options && !strcmp(arg, "--replace") && !replace) replace = 1;
        else if (options && !copying && !strcmp(arg, "--text") && !text) text = 1;
        else if (options && !copying && !strcmp(arg, "--date") && !date_arg && i + 1 < argc) date_arg = argv[++i];
        else if (options && arg[0] == '-') return fail("unknown, duplicate or incomplete write option");
        else if (n < 3) args[n++] = arg;
        else return fail("too many arguments");
    }
    if (n != 3 || !output)
        return fail("put/cp require three arguments and --output NEW_IMAGE (see --help)");
    d = calloc(1, sizeof(*d));
    if (!d) return fail("out of memory");
    if (image_load(&d->image, copying ? args[2] : args[0]) || read_directory(d)) goto done;
    if (d->unixv6) {
        unsigned permissions = 0644;
        if (text || date_arg) { fail("--text and --date are not supported on UNIX V6"); goto done; }
        if (copying) {
            V6Inode inode;
            unsigned number;
            source = calloc(1, sizeof(*source));
            if (!source) { fail("out of memory"); goto done; }
            if (image_load(&source->image, args[0]) || read_directory(source)) goto done;
            if (!source->unixv6) { fail("cp requires matching filesystems"); goto done; }
            if (v6_lookup(source, args[1], &number, &inode)) goto done;
            if (inode.mode & 060000) { fail("UNIX V6 cp requires a regular file"); goto done; }
            data = v6_data(source, &inode);
            if (!data) goto done;
            length = inode.size;
            permissions = inode.mode & 0777;
        } else if (host_file(args[2], 0, 0xffffffu, &data, &length)) goto done;
        result = v6_insert(d, args[1], data, length, replace, permissions, output);
        goto done;
    }
    if (d->image.nblocks != RX_BLOCKS || d->volume_blocks > RX_BLOCKS) {
        fail("writing is supported only for complete RX01 images"); goto done;
    }
    if (date_arg && parse_date(date_arg, d->rt11, &date)) goto done;
    if (copying) {
        unsigned j;
        source = calloc(1, sizeof(*source));
        if (!source) { fail("out of memory"); goto done; }
        if (image_load(&source->image, args[0]) || read_directory(source)) goto done;
        if (source->unixv6) { fail("cp from UNIX V6 is not supported; use cat --raw"); goto done; }
        if (source->rt11 != d->rt11) { fail("cp requires the same filesystem on source and destination"); goto done; }
        if (!source->rt11 && xxdp_allocation_ok(source)) goto done;
        for (j = 0; j < source->nfiles; ++j)
            if (same_name(source->files[j].name, args[1])) e = &source->files[j];
        if (!e) { fail("source file not found"); goto done; }
        if (d->rt11 && (e->status & ~(0140000u | 02000u))) {
            fail("cannot copy file with unsupported RT-11 attributes"); goto done;
        }
        date = e->date;
        status = e->status;
        data = file_data(source, e, &length);
        if (!data) goto done;
    } else {
        if (host_file(args[2], text, LOGICAL_SIZE, &data, &length)) goto done;
        if (!length) { /* host deposits use one NUL-filled block for empty files */
            length = d->rt11 ? BLOCK_SIZE : PAYLOAD;
            memset(data, 0, length);
        }
    }
    if (d->rt11) {
        if (insert_file(d, args[1], data, length, date, status, replace)) goto done;
    } else if (insert_xxdp(d, args[1], data, length, date, e, replace)) goto done;
    result = save_image(d, output);
done:
    free(data); disk_free(source); disk_free(d);
    return result;
}

static int mkdir_command(int argc, char **argv)
{
    Disk *d;
    int result = -1;
    if (argc != 6 || strcmp(argv[4], "--output"))
        return fail("mkdir requires IMAGE UNIX_PATH --output NEW_IMAGE");
    d = calloc(1, sizeof(*d));
    if (!d) return fail("out of memory");
    if (!image_load(&d->image, argv[2]) && !read_directory(d)) {
        if (!d->unixv6) fail("mkdir is supported only on UNIX V6");
        else result = v6_insert(d, argv[3], NULL, 0, 0, 040755, argv[5]);
    }
    disk_free(d);
    return result;
}

static int convert_command(int argc, char **argv)
{
    Image image = {0};
    int physical, result;
    if (argc != 6 || strcmp(argv[4], "--output") ||
        (strcmp(argv[2], "--physical") && strcmp(argv[2], "--logical")))
        return fail("convert requires --physical/--logical IMAGE --output NEW_IMAGE");
    physical = !strcmp(argv[2], "--physical");
    if (image_load(&image, argv[3])) return -1;
    if (image.nblocks != RX_BLOCKS) {
        image_free(&image);
        return fail("layout conversion is supported only for RX01");
    }
    image.kind = physical ? IMAGE_RX_PHYSICAL : IMAGE_RX_LOGICAL;
    result = image_save(&image, argv[5]);
    image_free(&image);
    return result;
}

static void usage(FILE *out)
{
    fputs("Usage: dskutil ls IMAGE [UNIX_PATH]\n"
          "       dskutil cat [--raw] IMAGE NAME.EXT|UNIX_PATH\n"
          "       dskutil put [--text] [--replace] [--date YYYY-MM-DD]\n"
          "                  IMAGE FILE HOST_FILE --output NEW_IMAGE\n"
          "       dskutil cp [--replace] SOURCE_IMAGE FILE DEST_IMAGE --output NEW_IMAGE\n"
          "       dskutil mkdir IMAGE UNIX_PATH --output NEW_IMAGE\n"
          "       dskutil convert --physical/--logical IMAGE --output NEW_IMAGE\n"
          "\nRead XXDP, RT-11 or UNIX V6 on raw RX01/RK/RL images (auto-detected).\n"
          "UNIX V6 uses case-sensitive paths and exact file sizes.\n"
          "cat defaults to a hex/ASCII dump; --raw extracts binary data.\n"
          "Writing: UNIX V6, or XXDP/RT-11 on RX01. cp requires matching filesystems.\n"
          "mkdir is UNIX V6 only; the parent directory must already exist.\n"
          "--text and --date are not supported on UNIX V6.\n"
          "--output is required and must not exist. Originals are never modified.\n"
          "--text: ASCII to CR LF, preserving columns; binary is the default.\n"
          "put: undated by default; --date: RT-11 1972..2003, XXDP 1970..2002.\n"
          "cp: preserves dates and file attributes, including XXDP compression flags.\n"
          "convert: logical to physical adds zero-filled track 0; reverse drops it.\n", out);
}

int main(int argc, char **argv)
{
    Disk *d;
    const char *image, *name = NULL;
    int raw = 0, listing = 0, result;
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc >= 2 && !strcmp(argv[1], "mkdir"))
        return mkdir_command(argc, argv) ? EXIT_FAILURE : EXIT_SUCCESS;
    if (argc >= 2 && !strcmp(argv[1], "convert"))
        return convert_command(argc, argv) ? EXIT_FAILURE : EXIT_SUCCESS;
    if (argc >= 2 && (!strcmp(argv[1], "put") || !strcmp(argv[1], "cp")))
        return write_command(argc, argv, !strcmp(argv[1], "cp")) ? EXIT_FAILURE : EXIT_SUCCESS;
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "ls")) {
        listing = 1;
        image = argv[2];
        if (argc == 4) name = argv[3];
    } else if (argc == 4 && !strcmp(argv[1], "cat")) {
        image = argv[2];
        name = argv[3];
    } else if (argc == 5 && !strcmp(argv[1], "cat") && !strcmp(argv[2], "--raw")) {
        raw = 1;
        image = argv[3];
        name = argv[4];
    } else {
        usage(stderr);
        return EXIT_FAILURE;
    }
    d = calloc(1, sizeof(*d));
    if (!d) return fail("out of memory"), EXIT_FAILURE;
    result = image_load(&d->image, image);
    if (!result) result = read_directory(d);
    if (!result) {
        if (d->unixv6) result = v6_command(d, name, listing, raw);
        else if (listing && name) result = fail("directory paths are supported only on UNIX V6");
        else if (listing) list(d);
        else result = cat_file(d, name, raw);
    }
    disk_free(d);
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fail("cannot write stdout");
        result = -1;
    }
    return result ? EXIT_FAILURE : EXIT_SUCCESS;
}
