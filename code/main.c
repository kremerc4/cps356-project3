/*
 * Project 3 - Shell Simulator with Recycle Bin
 * CPS 356 - Operating Systems
 *
 * The virtual file system lives in ONE binary file (vdisk.bin).. uses the layout from Persistence Part 2:
 *
 * Quick Visual of whats going on:
 *   block 0      block 1        block 2       blocks 3..66        blocks 67..1023
 *   +-----------+--------------+-------------+-------------------+----------------+
 *   | Superblock| inode bitmap | data bitmap | inode table       | data region    |
 *   |    (S)    |     (i)      |     (d)     | 128 inodes x 256B | 957 x 512B     |
 *   +-----------+--------------+-------------+-------------------+----------------+
 *
 * Some Notes
 *     - Each file/directory has an inode (its low-level name = inode number).
 *     - A directory is a file whose data is a list of (name, inode number) pairs,
 *       starting with "." and "..".
 *     - The Recycle Bin is a hidden directory (inode 1). rm works like rename():
 *       the entry is moved from its parent directory into the bin directory,
 *       so the inode and data blocks are NOT freed yet.
 *     - delete / emptybin unlink the item from the bin. Its link count drops to 0,
 *       so the inode and data blocks are freed (like unlink() in the lecture).
 *
 * To Build It:
 *     gcc -Wall -Wextra -o main main.c
 *
 * Run:   ./main
 */

// This was in Lab 10, slide 5 (#include list) and Lab 11, slide 6 (one comment per header)
#include <stdio.h>     //Standard I/O functions (e.g., printf, fgets, rename).
#include <stdlib.h>    //General utilities (e.g., atoi).
#include <fcntl.h>     //File control options (e.g., open, O_RDONLY, O_CREAT).
#include <unistd.h>    //POSIX system calls (e.g., read, write, close, fsync).
#include <sys/stat.h>  //File metadata and permissions.
#include <sys/types.h> //System data types (e.g., ssize_t, off_t).
#include <stdint.h>    //Fixed-width integer types (e.g., uint8_t, uint32_t).
#include <string.h>    //String and memory operations (e.g., strcpy, memset).
#include <errno.h>     //Error numbers (e.g., ENOENT).
#include <time.h>      //Time functions (e.g., time, strftime).
#include <pthread.h>   // Threads and locks to deal with race conditions


/* =====================================================================
*  Disk geometry
* ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slides 36-38 (disk divided into fixed-size blocks; 256-byte inodes)
// This was in Lecture 16 (Persistence Part 1), slide 33 (only a single 512-byte write is atomic -> BLOCK_SIZE 512)

#define DISK_FILE          "vdisk.bin"
#define DISK_MAGIC         0x43505333   // "CPS3"
#define BLOCK_SIZE         512          // one sector: the only write a disk guarantees is atomic
#define NUM_BLOCKS         1024         // 512 KB virtual disk
#define NUM_INODES         128
#define INODE_SIZE         256          // same inode size as the lecture example
#define INODES_PER_BLOCK   (BLOCK_SIZE / INODE_SIZE)

#define SUPERBLOCK_BLOCK   0
#define INODE_BITMAP_BLOCK 1
#define DATA_BITMAP_BLOCK  2
#define INODE_TABLE_START  3
#define INODE_TABLE_BLOCKS (NUM_INODES / INODES_PER_BLOCK)
#define DATA_START         (INODE_TABLE_START + INODE_TABLE_BLOCKS)
#define NUM_DATA_BLOCKS    (NUM_BLOCKS - DATA_START)

#define NUM_DIRECT         16           // direct pointers per inode (max file = 8 KB)
#define MAX_NAME           60
#define ORIG_PATH_LEN      128
#define DIR_ENTRY_SIZE     64
#define ENTRIES_PER_BLOCK  (BLOCK_SIZE / DIR_ENTRY_SIZE)
#define MAX_PATH           512
#define MAX_LINE           16384
#define MAX_ARGS           8

#define ROOT_INUM          0
#define BIN_INUM           1            // hidden Recycle Bin directory

#define TYPE_FREE          0
#define TYPE_FILE          1
#define TYPE_DIR           2


/* =====================================================================
*  On-disk structures
* ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slide 40 (superblock: number of inodes, where the inode table starts)
// Superblock: information about this particular file system (read first at mount)
typedef struct {
    uint32_t magic;
    uint32_t block_size;
    uint32_t num_blocks;
    uint32_t num_inodes;
    uint32_t inode_table_start;
    uint32_t data_start;
    uint32_t next_generation;   // gives every new inode a unique generation number
    uint32_t next_delete_seq;   // order in which items entered the Recycle Bin
} superblock_t;

// This was in Lecture 17 (Persistence Part 2), slides 41-42 (inode contents: type, size, blocks, times)
// This was in Lecture 17 (Persistence Part 2), slide 17 (struct stat fields: links, atime/mtime/ctime)
// This was in Lecture 17 (Persistence Part 2), slide 44 (direct pointers; no indirect blocks needed at this size)
// This was in the project spec, "Important" note (Recycle Bin metadata fields)
// Inode: all information about a file except its name (names live in directories)
typedef struct {
    uint16_t type;              // TYPE_FREE, TYPE_FILE, TYPE_DIR
    uint16_t links;             // number of directory entries that refer to this inode
    uint32_t size;              // bytes
    uint32_t num_blocks;        // data blocks in use
    uint32_t generation;        // changes every time this inode number is reused
    uint32_t atime;             // last access
    uint32_t mtime;             // last modification
    uint32_t ctime;             // creation / last status change
    int32_t  direct[NUM_DIRECT];// direct pointers to data blocks

    // Recycle Bin metadata (only meaningful while in_bin == 1)
    uint32_t in_bin;
    uint32_t orig_parent;       // inode number of the original parent directory
    uint32_t orig_parent_gen;   // generation of that directory at delete time
    uint32_t deleted_at;        // time of deletion
    uint32_t delete_seq;        // deletion order
    char     orig_path[ORIG_PATH_LEN];
    uint8_t  unused[16];        // pad to exactly 256 bytes
} inode_t;

// This was in Lecture 17 (Persistence Part 2), slides 7 and 48-49 (directory = list of (name, inode number) pairs)
// Directory entry: (user-readable name, low-level name) pair
typedef struct {
    int32_t inum;               // -1 = free slot
    char    name[MAX_NAME];
} dir_entry_t;

_Static_assert(sizeof(inode_t) == INODE_SIZE, "inode must be 256 bytes");
_Static_assert(sizeof(dir_entry_t) == DIR_ENTRY_SIZE, "dir entry must be 64 bytes");

// This was in Lecture 18 (Persistence Part 3), slide 7 (dirty inodes/bitmaps/data sit in the buffer cache first)
// The whole disk is cached in memory (like the buffer cache) and written back
// to vdisk.bin by sync_disk() after every change and on exit.
static _Alignas(8) uint8_t disk[NUM_BLOCKS][BLOCK_SIZE];
static superblock_t *sb = (superblock_t *)disk[SUPERBLOCK_BLOCK];
static int cwd = ROOT_INUM;


/* =====================================================================
*  Allocation structures: bitmaps (0 = free, 1 = in use)
* ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slides 39 and 51 (inode bitmap + data bitmap, 0 = free, 1 = in use)
// I like thinking of the bitmap block as a parking lot:
//   - each byte is one row of 8 parking spaces
//   - space index lives in row (index / 8), spot (index % 8)
//   - 1 = space taken, 0 = space free
// but if two cars enter the lot at the same time, we may encounter a "race" condition.. lol

// Look at one space on the board: returns 1 if taken, 0 if free
int bitmap_get(int block, int index) {
    uint8_t row = disk[block][index / 8];   // find the row this space is in
    int spot = index % 8;                   // find the spot within that row

    // Slide the row over so our spot is at the front, then cover every other spot
    return (row >> spot) & 1;
}

// Change the sign on one space without touching its neighbors
void bitmap_set(int block, int index, int value) {
    int spot = index % 8;
    uint8_t mask = (uint8_t)(1 << spot);    // a row with only our spot lit

    if (value) {
        // Mark taken: OR in the mask, spaces already taken stay taken
        disk[block][index / 8] |= mask;
    } else {
        // Mark free: AND with the flipped mask, only our spot gets cleared
        disk[block][index / 8] &= (uint8_t)~mask;
    }
}


/* =====================================================================
*  Inodes and data blocks
* ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slide 41 (computing an inode's location from its number)
// This was in Lecture 17 (Persistence Part 2), slide 51 (allocate by searching the bitmap)
// This was in Lecture 17 (Persistence Part 2), slide 25 (free inode + data blocks when link count reaches zero)

// Search the data bitmap for a free block; returns its absolute block number

// This was in Lab 9, slides 5-7 (a shared pthread_mutex_t guarding a critical section)
// The gate for the data bitmap: only one thread may check-and-claim a space at a time
pthread_mutex_t data_bitmap_lock = PTHREAD_MUTEX_INITIALIZER;

// This was in Lecture 17 (Persistence Part 2), slide 51 (allocate by searching the bitmap)
// Find a free parking space, claim it, and return its absolute block number (-1 = disk full)
int alloc_block(void) {
    pthread_mutex_lock(&data_bitmap_lock);      // close the gate: check + claim happen together

    for (int i = 0; i < NUM_DATA_BLOCKS; i++) {
        if (!bitmap_get(DATA_BITMAP_BLOCK, i)) {    // is space i free?
            bitmap_set(DATA_BITMAP_BLOCK, i, 1);    // claim it before anyone else can look
            pthread_mutex_unlock(&data_bitmap_lock);  // open the gate

            memset(disk[DATA_START + i], 0, BLOCK_SIZE); // clear old data (block is ours now)
            return DATA_START + i;
        }
    }

    pthread_mutex_unlock(&data_bitmap_lock);    // every path out must unlock
    return -1; // disk full: no free spaces
}

// Give a parking space back
void free_block(int block) {
    pthread_mutex_lock(&data_bitmap_lock);
    bitmap_set(DATA_BITMAP_BLOCK, block - DATA_START, 0);
    pthread_mutex_unlock(&data_bitmap_lock);
}

// Count the free parking spaces
int count_free_blocks(void) {
    int count = 0;
    pthread_mutex_lock(&data_bitmap_lock);
    for (int i = 0; i < NUM_DATA_BLOCKS; i++) {
        if (!bitmap_get(DATA_BITMAP_BLOCK, i)) count++;
    }
    pthread_mutex_unlock(&data_bitmap_lock);
    return count;
}

// Locate inode number inum inside the inode table (Persistence Part 2):
// offset = inum * sizeof(inode), block = inode_table_start + offset / block_size
inode_t *get_inode(int inum) {
    int block = INODE_TABLE_START + (inum * INODE_SIZE) / BLOCK_SIZE;
    int offset = (inum * INODE_SIZE) % BLOCK_SIZE;
    return (inode_t *)(disk[block] + offset);
}

// Search the inode bitmap for a free inode
// This was in Lab 9, slides 5-7 (a shared pthread_mutex_t guarding a critical section)
// The gate for the inode bitmap. Separate from data_bitmap_lock, so creating a
// file record never makes a thread waiting on a data block wait too.
pthread_mutex_t inode_bitmap_lock = PTHREAD_MUTEX_INITIALIZER;

// This was in Lecture 17 (Persistence Part 2), slides 41-42 and 51 (inode contents; allocate by searching the bitmap)
// Find a free space in the inode lot, claim it, and set up a fresh record (-1 = no free inodes)
int alloc_inode(uint16_t type) {
    int inum = -1;
    uint32_t generation = 0;

    pthread_mutex_lock(&inode_bitmap_lock);     // close the gate for citical section.. check + claim happen together
    for (int i = 0; i < NUM_INODES; i++) {
        if (!bitmap_get(INODE_BITMAP_BLOCK, i)) {   // checks if space i is free
            bitmap_set(INODE_BITMAP_BLOCK, i, 1);   // claims that spot
            inum = i;
            generation = sb->next_generation++;     // shared counter where ++ is read, add, write
            break;
        }
    }
    pthread_mutex_unlock(&inode_bitmap_lock);   // exit critical section after

    if (inum == -1) {
        return -1; // full
    }

    // The record is ours now, so it can be filled in outside the lock
    inode_t *ip = get_inode(inum);
    memset(ip, 0, sizeof(inode_t));             // wipe whatever the last owner left
    ip->type = type;
    ip->generation = generation;
    ip->atime = ip->mtime = ip->ctime = (uint32_t)time(NULL);
    for (int k = 0; k < NUM_DIRECT; k++) {
        ip->direct[k] = -1;                     // -1 = no data block yet
    }
    return inum;
}

// This was in Lecture 17 (Persistence Part 2), slide 25 (link count reaches zero -> free the inode and its data blocks)
// Give back every data block, wipe the record, then free the inode's space
void free_inode(int inum) {
    inode_t *ip = get_inode(inum);

    // 1. Return the data blocks. free_block() takes data_bitmap_lock itself,
    //    and we hold NO other lock here, so there is no circular wait (Lab 9).
    for (uint32_t k = 0; k < ip->num_blocks; k++) {
        free_block(ip->direct[k]);
    }

    // 2. Wipe the record before the space is marked free, so nobody can
    //    claim it while it still holds old data
    memset(ip, 0, sizeof(inode_t));

    // 3. Mark the inode free
    pthread_mutex_lock(&inode_bitmap_lock);
    bitmap_set(INODE_BITMAP_BLOCK, inum, 0);
    pthread_mutex_unlock(&inode_bitmap_lock);
}


/* =====================================================================
 *  Directory helpers
 * ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slides 48-49 (directory = list of (name, inode number) entries)
// Find line number `index` on a directory's guest list.
// 8 lines fit in one block, so which block = index / 8, which line in it = index % 8, same logic I mentioned before
dir_entry_t *dir_entry_at(inode_t *dp, int index) {
    int block = dp->direct[index / ENTRIES_PER_BLOCK];
    int offset = (index % ENTRIES_PER_BLOCK)*DIR_ENTRY_SIZE;
    return (dir_entry_t *)(disk[block] + offset); // applies the logic
}

// How many lines the list has room for so far
int dir_num_slots(inode_t *dp) {
    return (int)(dp->size / DIR_ENTRY_SIZE);
}

// This was in Lecture 17 (Persistence Part 2), slide 20 (every directory has "." and "..")
// Is this one of the two special lines every list starts with?
int is_dot_entry(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

// This was in Lecture 17 (Persistence Part 2), slide 52 (find a name by reading the directory's data blocks)
// Look a name up on the list: returns its inode number, or -1 if its not there...
int dir_lookup(int dir_inum, const char *name) {
    inode_t *dp = get_inode(dir_inum);
    for (int i = 0; i < dir_num_slots(dp); i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (de->inum >= 0 && strcmp(de->name, name) == 0) {  // skip the crossed-out ones
            return de->inum;
        }
    }
    return -1; // nope
}

// The reverse lookup: what name does this list use for inode `inum`? (we use tgis to build the paths)
int dir_find_name(int dir_inum, int inum, char *name_out) {
    inode_t *dp = get_inode(dir_inum);
    for (int i = 0; i < dir_num_slots(dp); i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (de->inum == inum && !is_dot_entry(de->name)) {
            strcpy(name_out, de->name);
            return 0;
        }
    }
    return -1;
}

// Write a new line on the list. Returns -1 if there is no room left
int dir_add_entry(int dir_inum, const char *name, int inum) {
    inode_t *dp = get_inode(dir_inum);
    int slots = dir_num_slots(dp);

    // 1. Reuse a crossed-out line if there is one
    for (int i = 0; i < slots; i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (de->inum < 0) {
            de->inum = inum;
            snprintf(de->name, MAX_NAME, "%s", name);
            dp->mtime = (uint32_t)time(NULL);
            return 0;
        }
    }

    // 2. Otherwise add a line at the end.. will return -1 if full
    if (slots % ENTRIES_PER_BLOCK == 0) {
        if (dp->num_blocks == NUM_DIRECT) {
            return -1; 
        }
        int block = alloc_block();
        if (block == -1) {
            return -1;
        }
        dp->direct[dp->num_blocks++] = block;
    }
    dir_entry_t *de = dir_entry_at(dp, slots);
    de->inum = inum;
    snprintf(de->name, MAX_NAME, "%s", name);
    dp->size += DIR_ENTRY_SIZE; // gotta increment size counter
    dp->mtime = (uint32_t)time(NULL);
    return 0; // sucess
}

// This was in Lecture 17 (Persistence Part 2), slide 19 (unlink() removes a name from the directory)
// Cross a line off the list.. match the name and inode number, because the Recycle Bin can tecnically hold multiple items with the same name
void dir_remove_entry(int dir_inum, const char *name, int inum) {
    inode_t *dp = get_inode(dir_inum);
    for (int i = 0; i < dir_num_slots(dp); i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (de->inum == inum && strcmp(de->name, name) == 0) {
            de->inum = -1; //line can be reused
            de->name[0] = '\0';
            dp->mtime = (uint32_t)time(NULL);
            return; // boom
        }
    }
}

// Point a directory's ".." line at a new parent (for when dir gets moved)
void dir_set_parent(int dir_inum, int parent_inum) {
    inode_t *dp = get_inode(dir_inum);
    for (int i = 0; i < dir_num_slots(dp); i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (strcmp(de->name, "..") == 0) {
            de->inum = parent_inum;
            return;
        }
    }
}

// This was in Lecture 17 (Persistence Part 2), slide 22 (DIR is EMPPTY when only "." and "..")
// Count the real lines: everything except crossed-out lines, "." and ".."
int dir_count_entries(int dir_inum) {
    inode_t *dp = get_inode(dir_inum);
    int count = 0;
    for (int i = 0; i < dir_num_slots(dp); i++) {
        dir_entry_t *de = dir_entry_at(dp, i);
        if (de->inum >= 0 && !is_dot_entry(de->name)) {
            count++;
        }
    }
    return count; // return counter, I like this better than a global counter personally
}


/* =====================================================================
 *  Path and name operations
 * ===================================================================== */


// Absolute path of a directory: follow ".." up to the root,
// then look up each directory's name in its parent
void get_path(int dir_inum, char *out, size_t out_size) {
    int chain[NUM_INODES];
    int depth = 0;

    // Build a chain of directory inodes from the given directory up to the root or bin directory
    while (dir_inum != ROOT_INUM && dir_inum != BIN_INUM && depth < NUM_INODES) {
        chain[depth++] = dir_inum;
        dir_inum = dir_lookup(dir_inum, "..");
    }
   
    // If the chain is empty, we are at the root directory
    if (depth == 0) {
        snprintf(out, out_size, "/");
        return;
    }
    
    // Print the path components in reverse order to build the absolute path
    size_t pos = 0;
    out[0] = '\0';
    for (int k = depth - 1; k >= 0 && pos < out_size; k--) {
        char name[MAX_NAME] = "?";
        dir_find_name(dir_lookup(chain[k], ".."), chain[k], name);
        int written = snprintf(out + pos, out_size - pos, "/%s", name);
        if (written < 0) break;
        pos += (size_t)written;
    }
}

// Check if directory a is an ancestor of (or the same as) directory b.
// Returns 1 if a is an ancestor of b or if a and b are the same directory, 0 otherwise.
int is_ancestor(int a, int b) {
    for (int steps = 0; steps < NUM_INODES; steps++) {
        if (a == b) return 1;
        if (b == ROOT_INUM) return 0;
        b = dir_lookup(b, "..");
    }
    return 0;
}

// This was in Lecture 17 (Persistence Part 2), slide 8 (absolute vs. relative path names)
// This was in Lecture 17 (Persistence Part 2), slide 52 (open("/foo/bar"): start at root, look up one component at a time)
// Resolve a path string to an inode number, starting from the root if the path is absolute, otherwise from the current working directory.
// Returns the inode number of the resolved path, or -1 if the path is invalid or cannot be resolved.
int resolve_path(const char *path) {
    char buf[MAX_PATH];
    snprintf(buf, sizeof(buf), "%s", path);

    int cur = (buf[0] == '/') ? ROOT_INUM : cwd;
    char *save = NULL;
    for (char *tok = strtok_r(buf, "/", &save); tok != NULL; tok = strtok_r(NULL, "/", &save)) {
        if (get_inode(cur)->type != TYPE_DIR) return -1;
        cur = dir_lookup(cur, tok); // "." and ".." are real entries, so they just work
        if (cur == -1) return -1;
    }
    return cur;
}

// Check if valid name, reject empty names, ".", "..", names with "/", and names that are too long.
// Returns 1 if the name is valid, 0 otherwise.
int valid_name(const char *name) {
    return name[0] != '\0' && !is_dot_entry(name) && strchr(name, '/') == NULL &&
           strlen(name) < MAX_NAME;
}

// Split "a/b/c" into the parent directory inode (a/b) and the final name (c); print an error and return -1 if invalid.
int split_path(const char *path, int *parent_out, char *name_out) {
    char buf[MAX_PATH];
    snprintf(buf, sizeof(buf), "%s", path);
    size_t len = strlen(buf);
    while (len > 1 && buf[len - 1] == '/') {
        buf[--len] = '\0'; // remove trailing '/'
    }

    int parent;
    char *name;
    char *slash = strrchr(buf, '/');
    if (slash == NULL) {
        parent = cwd;
        name = buf;
    } else {
        name = slash + 1;
        if (slash == buf) {
            parent = ROOT_INUM;
        } else {
            *slash = '\0';
            parent = resolve_path(buf);
        }
    }
    if (parent == -1 || get_inode(parent)->type != TYPE_DIR) {
        printf("Error: directory for \"%s\" not found.\n", path);
        return -1;
    }
    if (!valid_name(name)) {
        printf("Error: invalid name \"%s\".\n", name);
        return -1;
    }
    *parent_out = parent;
    memcpy(name_out, name, strlen(name) + 1);
    return 0;
}


/* =====================================================================
 *  Creating, moving, reading and writing
 * ===================================================================== */


// This was in Lecture 17 (Persistence Part 2), slide 9 (open() with O_CREAT creates a file)
// This was in Lecture 17 (Persistence Part 2), slide 20 (a new directory gets "." and "..")
// This was in Lecture 17 (Persistence Part 2), slide 54 (creating a file allocates an inode AND a directory entry)
// This was in the project spec: "File or directory already exists" / "Disk full" cases
// Check the name is free, allocate an inode, give directories "." and "..", add the entry to the parent, set link counts.
int create_node(int parent, const char *name, uint16_t type) {
    // Check if the name is already used in the parent directory
    if (dir_lookup(parent, name) != -1) {
        printf("Error: \"%s\" already exists.\n", name);
        return -1;
    }

    // Allocate a new inode for the file or directory
    int inum = alloc_inode(type);
    if (inum == -1) {
        printf("Error: disk full (no free inodes). Try emptying the Recycle Bin.\n");
        return -1;
    }
    // Get the inode structure for the newly allocated inode
    inode_t *ip = get_inode(inum);

    // Initialize the inode with the correct type and link count
    if (type == TYPE_DIR) {
        // A new directory has two entries: "." (itself) and ".." (parent)
        if (dir_add_entry(inum, ".", inum) == -1 || dir_add_entry(inum, "..", parent) == -1) {
            free_inode(inum);
            printf("Error: disk full (no free data blocks).\n");
            return -1;
        }
        ip->links = 2;                 // its entry in the parent + its own "."
    } else {
        ip->links = 1;
    }

    // Add the new entry to the parent directory, ensuring the parent has enough space for the new entry
    if (dir_add_entry(parent, name, inum) == -1) {
        free_inode(inum);
        printf("Error: disk full (no room for a new entry in this directory).\n");
        return -1;
    }

    // If the new node is a directory, increment the parent's link count to account for the child's ".." entry
    if (type == TYPE_DIR) {
        get_inode(parent)->links++;    // the child's ".." refers to the parent
    }

    // Return the inode number of the newly created file or directory
    return inum;
}

// This was in Lecture 17 (Persistence Part 2), slide 16 (mv uses rename(), which is atomic)
// Move an entry from one directory to another, like rename().
// The new name is added before the old one is removed, so a failure never loses the item.
int move_entry(int inum, int old_dir, const char *old_name, int new_dir, const char *new_name) {
    // First, add the new entry to the destination directory. If this fails, we do not remove the old entry, ensuring the item is never lost.
    if (dir_add_entry(new_dir, new_name, inum) == -1) {
        printf("Error: disk full (no room for the entry in the destination).\n");
        return -1;
    }

    // Remove the old entry from the source directory.
    dir_remove_entry(old_dir, old_name, inum);

    // If the item being moved is a directory and the source and destination directories are different, update the ".." entry and the link counts accordingly.
    inode_t *ip = get_inode(inum);
    if (ip->type == TYPE_DIR && old_dir != new_dir) {
        dir_set_parent(inum, new_dir);
        get_inode(old_dir)->links--;
        get_inode(new_dir)->links++;
    }

    // Update the inode's change time to reflect the move operation.
    ip->ctime = (uint32_t)time(NULL);
    return 0;
}

// This was in Lecture 17 (Persistence Part 2), slide 9 (O_TRUNC: old contents are discarded)
// This was in Lecture 17 (Persistence Part 2), slide 54 (a write updates the data bitmap, inode and data block)
// This was in the project spec: "Disk full" case
// Check there is enough space, free the old blocks, allocate new ones, copy the data in, update size and mtime.
int write_data(int inum, const char *data, size_t len) {
    // Get the inode for the file we are writing to
    inode_t *ip = get_inode(inum);

    // Calculate the number of blocks needed to store the new data
    int needed = (int)((len + BLOCK_SIZE - 1) / BLOCK_SIZE);

    // Check if the new data exceeds the maximum file size allowed by the direct block pointers
    if (needed > NUM_DIRECT) {
        printf("Error: file too large (max %d bytes).\n", NUM_DIRECT * BLOCK_SIZE);
        return -1;
    }

    // Check if there is enough free space on the disk to accommodate the new data blocks
    if (needed > count_free_blocks() + (int)ip->num_blocks) {
        printf("Error: disk full (need %d blocks, %d available). Try emptying the Recycle Bin.\n",
               needed, count_free_blocks() + (int)ip->num_blocks);
        return -1;
    }

    // Release the old blocks, then allocate and fill new ones
    for (uint32_t k = 0; k < ip->num_blocks; k++) {
        free_block(ip->direct[k]);
        ip->direct[k] = -1;
    }
    ip->num_blocks = 0;
    for (int k = 0; k < needed; k++) {
        int block = alloc_block();
        size_t offset = (size_t)k * BLOCK_SIZE;
        size_t chunk = (len - offset < BLOCK_SIZE) ? len - offset : BLOCK_SIZE;
        memcpy(disk[block], data + offset, chunk);
        ip->direct[ip->num_blocks++] = block;
    }

    // Update the inode's metadata to reflect the new file size and modification times
    ip->size = (uint32_t)len;
    ip->mtime = ip->ctime = (uint32_t)time(NULL);
    return 0;
}

// This was in Lecture 17 (Persistence Part 2), slide 53 (read: follow the inode's block pointers, update access time)
// Copy a file's bytes into buf (buf must hold at least inode size bytes)
void read_data(int inum, char *buf) {
    inode_t *ip = get_inode(inum);
    uint32_t left = ip->size;
    for (uint32_t k = 0; k < ip->num_blocks && left > 0; k++) {
        uint32_t chunk = (left < BLOCK_SIZE) ? left : BLOCK_SIZE;
        memcpy(buf + (ip->size - left), disk[ip->direct[k]], chunk);
        left -= chunk;
    }
    ip->atime = (uint32_t)time(NULL);
}


/* =====================================================================
*  Persistence: mount, sync, format
* ===================================================================== */


// This was in the project spec, item 6 (Persistence across program executions)

// This was in Lecture 17 (Persistence Part 2), slide 31 (mkfs writes an empty file system starting with a root directory)
// Write an empty file system: superblock, root directory, Recycle Bin directory
void format_disk(void) {
    // Zero out entire virtual disk
    memset(disk, 0, sizeof(disk));

    // Initialize the superblock with the correct metadata for the file system
    sb->magic = DISK_MAGIC;
    sb->block_size = BLOCK_SIZE;
    sb->num_blocks = NUM_BLOCKS;
    sb->num_inodes = NUM_INODES;
    sb->inode_table_start = INODE_TABLE_START;
    sb->data_start = DATA_START;
    sb->next_generation = 1;
    sb->next_delete_seq = 1;

    // Allocate and initialize the root directory inode (inode 0)
    int root = alloc_inode(TYPE_DIR);       // inode 0
    dir_add_entry(root, ".", root);
    dir_add_entry(root, "..", root);        // the root is its own parent
    get_inode(root)->links = 2;

    // Allocate and initialize the recycle bin directory (inode 1)
    int bin = alloc_inode(TYPE_DIR);        // inode 1 (not linked into the tree)
    dir_add_entry(bin, ".", bin);
    dir_add_entry(bin, "..", bin);
    get_inode(bin)->links = 2;
}

// This was in Lab 10, slides 10-12 (open with O_CREAT|O_WRONLY|O_TRUNC 0644, write, perror, close)
// This was in Lecture 17 (Persistence Part 2), slides 14-16 (fsync() then rename() for an atomic file update)
// This was in Lecture 18 (Persistence Part 3), slides 3-11 (why: crash consistency)
// Save the disk safely: write a temp file, fsync() it, then rename() it over the old image. 
// Rename() is atomic, so a crash leaves either the old or the new disk, never a half-written one (Persistence Part 2, slide 16).
int sync_disk(void) {
    // Create a temporary file path for writing the disk image safely
    char tmp_path[] = DISK_FILE ".tmp";
    int fd = open(tmp_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    // Handle error if the temporary file cannot be opened
    if (fd == -1) {
        perror("Error opening disk file");
        return -1;
    }

    // Write the entire disk image to the temporary file
    const uint8_t *data = (const uint8_t *)disk;
    size_t total = sizeof(disk);
    size_t done = 0;
    while (done < total) {
        ssize_t bytes_written = write(fd, data + done, total - done);
        // Safely exit if writing fails
        if (bytes_written == -1) {
            perror("Error writing disk file");
            close(fd);
            return -1;
        }
        done += (size_t)bytes_written;
    }

    // Write the temporary file to the actual disk safely using fsync() and handle failure
    if (fsync(fd) == -1) {
        perror("Error syncing disk file");
    }
    close(fd);

    // Replace the old disk file with the temporary file atomically using rename()
    if (rename(tmp_path, DISK_FILE) == -1) {
        perror("Error replacing disk file");
        return -1;
    }

    // Return success
    return 0;
}

// This was in Lecture 18 (Persistence Part 3), slides 12-17 (fsck: superblock, inode state, bad/duplicate pointers, free blocks)
// A small file system checker (Persistence Part 3: fsck).
// Check the superblock, inode types vs. inode bitmap, bad/duplicate block pointers, and rebuild the data bitmap.
// Returns -1 if the superblock is bad, otherwise the number of repairs made.
int check_fs(int verbose) {
    // Superblock sanity checks
    if (sb->magic != DISK_MAGIC || sb->block_size != BLOCK_SIZE || sb->num_blocks != NUM_BLOCKS ||
        sb->num_inodes != NUM_INODES || sb->data_start != DATA_START) {
        return -1;
    }

    int repairs = 0;
    uint8_t block_in_use[NUM_DATA_BLOCKS];
    memset(block_in_use, 0, sizeof(block_in_use));

    for (int i = 0; i < NUM_INODES; i++) {
        inode_t *ip = get_inode(i);
        int marked = bitmap_get(INODE_BITMAP_BLOCK, i);

        // Inode state: type must be valid, and must agree with the inode bitmap
        if (ip->type != TYPE_FREE && ip->type != TYPE_FILE && ip->type != TYPE_DIR) {
            printf("fsck: inode %d has a bad type; clearing it.\n", i);
            memset(ip, 0, sizeof(inode_t));
            repairs++;
        }
        if (marked != (ip->type != TYPE_FREE)) {
            printf("fsck: inode bitmap wrong for inode %d; fixing.\n", i);
            bitmap_set(INODE_BITMAP_BLOCK, i, ip->type != TYPE_FREE);
            repairs++;
        }
        if (ip->type == TYPE_FREE) continue;

        // Bad and duplicate block pointers
        for (uint32_t k = 0; k < ip->num_blocks && k < NUM_DIRECT; k++) {
            int block = ip->direct[k];
            if (block < DATA_START || block >= NUM_BLOCKS) {
                printf("fsck: inode %d has a bad block pointer; truncating.\n", i);
                ip->num_blocks = k;
                if (ip->size > k * BLOCK_SIZE) ip->size = k * BLOCK_SIZE;
                repairs++;
                break;
            }
            if (block_in_use[block - DATA_START]) {
                printf("fsck: block %d is claimed by more than one inode.\n", block);
                repairs++;
            }
            block_in_use[block - DATA_START] = 1;
        }
    }

    // Free blocks: the data bitmap must match the blocks the inodes point to
    for (int b = 0; b < NUM_DATA_BLOCKS; b++) {
        if (bitmap_get(DATA_BITMAP_BLOCK, b) != block_in_use[b]) {
            bitmap_set(DATA_BITMAP_BLOCK, b, block_in_use[b]);
            repairs++;
        }
    }

    if (verbose || repairs > 0) {
        if (repairs == 0) {
            printf("File system check: clean.\n");
        } else {
            printf("File system check: %d problem(s) repaired.\n", repairs);
        }
    }
    return repairs;
}

// This was in Lecture 17 (Persistence Part 2), slides 32 and 40 (mount reads the superblock first)
// This was in Lab 10, slides 9-11 (open/perror pattern, checking errno)
// Open and read vdisk.bin into `disk`; Read superblock first; If it is missing or bad, call format_disk() and sync_disk().
void mount_disk(void) {
    // Open the virtual disk file for reading
    int fd = open(DISK_FILE, O_RDONLY);
    
    // Handle error from open() if the file does not exist or cannot be opened
    if (fd == -1) {
        // Print error is the file exists but cannot be opened
        if (errno != ENOENT) {
            perror("Error opening disk file");
        }

        // Format the virtual disk if it does not exist or cannot be opened
        printf("No virtual disk found. Creating %s ...\n", DISK_FILE);
        format_disk();
        sync_disk();
        return;
    }

    // Read the entire virtual disk into the `disk` array
    uint8_t *data = (uint8_t *)disk;
    size_t total = sizeof(disk);
    size_t done = 0;
    while (done < total) {
        ssize_t bytes_read = read(fd, data + done, total - done);
        if (bytes_read <= 0) break;
        done += (size_t)bytes_read;
    }

    // Close disk file
    close(fd);

    // Check if the disk was read successfully and if the file system is valid
    if (done != total || check_fs(0) == -1) {
        // Reformat the virtual disk if checks not passed
        printf("Virtual disk is damaged (bad superblock). Formatting a new one.\n");
        format_disk();
        sync_disk();
        return;
    }

    // Print final success message
    printf("Loaded virtual disk %s.\n", DISK_FILE);
}


/* =====================================================================
*  Shell commands. Each returns 1 if it changed the disk.
* ===================================================================== */


// This was in the project spec, "Supported Commands" (command names and arguments)
// This was in the project spec, "Example Session" (exact success/error message text)

// mkdir: create a new directory at the specified path. Returns 1 if the directory was created successfully and updated the virtual file system, 0 otherwise.
int do_mkdir(const char *path) {
    int parent;
    char name[MAX_NAME];
    
    // Split the given path into the parent directory and the new directory name, failing if the path is invalid
    if (split_path(path, &parent, name) == -1) return 0;
    // Attempt to create the new directory node in the parent directory, failing if the name is already used or if there is no space available
    if (create_node(parent, name, TYPE_DIR) == -1) return 0;

    // If the directory was created successfully, print a success message and return 1 to indicate the disk was modified
    printf("Directory created successfully.\n");
    return 1;
}

// touch: create an empty file, or update mtime if it already exists; print "File created successfully."
// Returns 1 if the file was created or updated successfully and the virtual file system was modified, 0 otherwise.
int do_touch(const char *path) {
    // Split the given path into the parent directory and the new file name, failing if the path is invalid
    int parent;
    char name[MAX_NAME];
    if (split_path(path, &parent, name) == -1) return 0;

    // Look up the file in the parent directory to see if it already exists
    int inum = dir_lookup(parent, name);

    // If the file already exists and is a regular file, update its timestamp and return success like in UNIX touch behavior
    if (inum != -1 && get_inode(inum)->type == TYPE_FILE) {
        get_inode(inum)->mtime = (uint32_t)time(NULL);
        printf("File \"%s\" already exists; timestamp updated.\n", name);
        return 1;
    }

    // If the file does not exist, attempt to create a new file node in the parent directory, failing if the name is already used or if there is no space available
    if (create_node(parent, name, TYPE_FILE) == -1) return 0;

    // If the file was created successfully, print a success message and return 1 to indicate the disk was modified
    printf("File created successfully.\n");
    return 1;
}

// ls: print "Directory is empty." or each entry as the directory `name` for directories, or `"name" (N bytes)` for files.
void do_ls(const char *path) {
    // Resolve the directory to list, defaulting to the current working directory if no path is provided
    int dir = (path == NULL) ? cwd : resolve_path(path);
    
    // If the directory could not be resolved, print an error message and return early
    if (dir == -1) {
        printf("Error: \"%s\" not found.\n", path);
        return;
    }

    // Get the inode for the resolved directory and check if it is indeed a directory
    inode_t *dp = get_inode(dir);
    if (dp->type != TYPE_DIR) {
        printf("Error: \"%s\" is not a directory.\n", path);
        return;
    }

    // If the directory has no entries, print a message and return early
    if (dir_count_entries(dir) == 0) {
        printf("Directory is empty.\n");
        return;
    }

    // Otherwise, iterate over the directory entries and print them, subdirectories first then files
    for (int pass = TYPE_DIR; pass >= TYPE_FILE; pass--) {
        for (int i = 0; i < dir_num_slots(dp); i++) {
            dir_entry_t *de = dir_entry_at(dp, i);
            if (de->inum < 0 || is_dot_entry(de->name)) continue;
            inode_t *ip = get_inode(de->inum);
            if (ip->type != pass) continue;
            if (pass == TYPE_DIR) {
                printf("%s\n", de->name);
            } else {
                printf("\"%s\" (%u bytes)\n", de->name, ip->size);
            }
        }
    }
}

// cd: resolve the path, make sure it is a directory, set cwd, default to root if no argument is provided.
void do_cd(const char *path) {
    // Resolve the target directory, defaulting to the root if no path is provided
    int target = (path == NULL) ? ROOT_INUM : resolve_path(path);

    // If the target directory could not be resolved, print an error message and return early
    if (target == -1) {
        printf("Error: directory \"%s\" not found.\n", path);
        return;
    }

    // Get the inode for the target directory and check if it is indeed a directory, error if not
    if (get_inode(target)->type != TYPE_DIR) {
        printf("Error: \"%s\" is not a directory.\n", path);
        return;
    }

    // Update the current working directory to the target directory
    cwd = target;
}

// pwd: print the absolute path of the current working directory using get_path()
void do_pwd(void) {
    char path[MAX_PATH];
    get_path(cwd, path, sizeof(path));
    printf("%s\n", path);
}

// write: create the file if needed, then write_data(). print "File written successfully."
int do_write(const char *path, const char *text) {
    // Resolve the target file's inode number, or -1 if it does not exist
    int inum = resolve_path(path);
    // Create the file if it does not exist, and write the provided text to it
    if (inum == -1) {
        int parent;
        char name[MAX_NAME];
        if (split_path(path, &parent, name) == -1) return 0;
        inum = create_node(parent, name, TYPE_FILE);
        if (inum == -1) return 0;
        if (write_data(inum, text, strlen(text)) == -1) {
            dir_remove_entry(parent, name, inum);
            free_inode(inum);
            return 0;
        }
        printf("File written successfully.\n");
        return 1;
    }

    // If the file already exists, check if it is a directory and error if so
    if (get_inode(inum)->type == TYPE_DIR) {
        printf("Error: \"%s\" is a directory.\n", path);
        return 0;
    }

    // Write the provided text to the existing file, replacing its contents
    if (write_data(inum, text, strlen(text)) == -1) return 0;
    printf("File written successfully.\n");
    return 1;
}

// read: print the file's contents (error if not found or a directory).
void do_read(const char *path) {
    // Resolve the path to the target file's inode number, or -1 if it does not exist
    int inum = resolve_path(path);
    if (inum == -1) {
        printf("Error: file \"%s\" not found.\n", path);
        return;
    }

    // Get the inode for the target file and check if it is a directory or empty
    inode_t *ip = get_inode(inum);
    if (ip->type == TYPE_DIR) {
        printf("Error: \"%s\" is a directory.\n", path);
        return;
    }
    if (ip->size == 0) {
        printf("(file is empty)\n");
        return;
    }

    // Read the file's contents into a buffer and print them to the console
    char buf[NUM_DIRECT * BLOCK_SIZE + 1];
    read_data(inum, buf);
    buf[ip->size] = '\0';
    printf("%s\n", buf);
}

// Find the inode number of a file or directory given its path
// Update the parent and name output parameters with the resolved path components.
// Returns the inode number of the target file or directory, or -1 if it does not exist.
int lookup_with_parent(const char *path, int *parent_out, char *name_out) {
    if (split_path(path, parent_out, name_out) == -1) return -1;
    int inum = dir_lookup(*parent_out, name_out);
    if (inum == -1) {
        printf("Error: \"%s\" not found.\n", path);
    }
    return inum;
}

// Resolve the destination path for cp or mv operations.
// If the destination is an existing directory, keep the source file's name inside it.
// Otherwise, treat the destination as the new full path for the file.
// Returns 0 on success, -1 on failure.
int resolve_dest(const char *dest, const char *src_name, int *parent_out, char *name_out) {
    int d = resolve_path(dest);
    if (d != -1 && get_inode(d)->type == TYPE_DIR) {
        *parent_out = d;
        strcpy(name_out, src_name);
        return 0;
    }
    return split_path(dest, parent_out, name_out);
}

// cp: copy a file's bytes into a new file at the destination.
int do_cp(const char *src_path, const char *dest_path) {
    // Look up the source file and its parent directory
    int src_parent, dest_parent;
    char src_name[MAX_NAME], dest_name[MAX_NAME];
    int src = lookup_with_parent(src_path, &src_parent, src_name);
    
    // If the source file could not be found, abort the copy operation.
    if (src == -1) return 0;

    // Check if the source is a directory; cp only works on files.
    if (get_inode(src)->type == TYPE_DIR) {
        printf("Error: cp only copies files; \"%s\" is a directory.\n", src_path);
        return 0;
    }

    // Resolve the destination path and determine the parent directory and file name.
    if (resolve_dest(dest_path, src_name, &dest_parent, dest_name) == -1) return 0;

    // Read the contents of the source file into a buffer.
    uint32_t size = get_inode(src)->size;
    char buf[NUM_DIRECT * BLOCK_SIZE];
    read_data(src, buf);

    // Create a new file node at the destination with the resolved parent and name.
    int inum = create_node(dest_parent, dest_name, TYPE_FILE);
    if (inum == -1) return 0;
    if (write_data(inum, buf, size) == -1) {
        dir_remove_entry(dest_parent, dest_name, inum);
        free_inode(inum);
        return 0;
    }
    printf("File copied successfully.\n");
    
    // Return 1 to indicate the copy operation was successful and an update to the file system occurred.
    return 1;
}

// mv: rename or move with move_entry(); block moving root, name clashes, and moving a directory into itself.
int do_mv(const char *src_path, const char *dest_path) {
    // Prevent moving the root directory.
    if (resolve_path(src_path) == ROOT_INUM) {
        printf("Error: cannot move the root directory.\n");
        return 0;
    }

    // Look up the source file and its parent directory, and resolve the destination path.
    int src_parent, dest_parent;
    char src_name[MAX_NAME], dest_name[MAX_NAME];
    int src = lookup_with_parent(src_path, &src_parent, src_name);
    
    // If the source file could not be found, abort the move operation.
    if (src == -1) return 0;

    // Resolve the destination path and determine the parent directory and file name. Abort if the destination path is invalid.
    if (resolve_dest(dest_path, src_name, &dest_parent, dest_name) == -1) return 0;

    int existing = dir_lookup(dest_parent, dest_name);
    // If the destination matches the source, print there is nothing to move and return 0.
    if (existing == src) {
        printf("Source and destination are the same; nothing to do.\n");
        return 0;
    }
    // If the destination already contains an entry with the same name, print an error and return 0.
    if (existing != -1) {
        printf("Error: \"%s\" already exists at the destination.\n", dest_name);
        return 0;
    }

    // Prevent moving a directory into itself.
    if (get_inode(src)->type == TYPE_DIR && is_ancestor(src, dest_parent)) {
        printf("Error: cannot move a directory into itself.\n");
        return 0;
    }

    // Perform the actual move operation using move_entry(). If it fails, return 0.
    if (move_entry(src, src_parent, src_name, dest_parent, dest_name) == -1) return 0;

    // If the move operation was successful, print a success message and return 1.
    printf("Moved successfully.\n");
    return 1;
}

// find: search for file and print is in recycling bin/specific path/ or does not exist
void do_find(const char *path) {
    // don't search for dot paths
    if (is_dot_entry(path)) printf("Invalid path\n");

    // loop through inodes
    for (int i = 0; i < NUM_INODES; i++) {
        inode_t *current = get_inode(i);
        if(current->type == TYPE_DIR && dir_lookup(i, path) != -1) {
            if(dir_lookup(BIN_INUM,path) != -1) {
                printf("%s is in the Recycling Bin\n", path);
                return;
            } else {
                printf("%s is on the disk\n", path);
                return;
            }
        }
    }

    printf("%s is not found\n", path);
}



/* =====================================================================
*  Recycle Bin operations
* ===================================================================== */


// This was in the project spec, "Recycle Bin Operations" + all required error cases

// This was in Lecture 17 (Persistence Part 2), slide 22 (rm on a non-empty directory must fail, like rmdir)
// rm: move an item to the Recycle Bin
// Reject root, non-empty directories and cwd; save the restore metadata in the inode; move_entry() into BIN_INUM.
int do_rm(const char *path) {
    // Reject attempts to remove the root directory
    if (resolve_path(path) == ROOT_INUM) {
        printf("Error: cannot remove the root directory.\n");
        return 0;
    }

    // Validate the path and retrieve its parent directory and name.
    int parent;
    char name[MAX_NAME];
    int inum = lookup_with_parent(path, &parent, name);
    if (inum == -1) return 0;

    // Get the inode for the target path
    inode_t *ip = get_inode(inum);

    // If the target is a directory, check if it is empty and not the current working directory.
    if (ip->type == TYPE_DIR) {
        if (dir_count_entries(inum) > 0) {
            printf("Error: directory \"%s\" is not empty.\n", name);
            return 0;
        }
        if (inum == cwd) {
            printf("Error: cannot remove the current working directory.\n");
            return 0;
        }
    }

    // Save the metadata needed to restore it later
    ip->orig_parent = (uint32_t)parent;
    ip->orig_parent_gen = get_inode(parent)->generation;
    get_path(parent, ip->orig_path, ORIG_PATH_LEN);
    ip->deleted_at = (uint32_t)time(NULL);
    ip->delete_seq = sb->next_delete_seq++;

    // Move into the bin directory, exit if it fails
    if (move_entry(inum, parent, name, BIN_INUM, name) == -1) return 0;
    ip->in_bin = 1;
    printf("\"%s\" has been moved to the Recycle Bin.\n", name);
    return 1;
}

// Collect the bin entries sorted by deletion order; returns the count
int list_bin(int *inums, char names[][MAX_NAME]) {
    // Get the inode for the bin directory and initialize the count of entries.
    inode_t *bp = get_inode(BIN_INUM);
    int count = 0;

    // Iterate over all directory slots in the bin directory and collect valid entries.
    for (int i = 0; i < dir_num_slots(bp); i++) {
        dir_entry_t *de = dir_entry_at(bp, i);
        if (de->inum < 0 || is_dot_entry(de->name)) continue;

        // Insertion sort by delete_seq to maintain the order of deletion.
        int j = count - 1;
        while (j >= 0 && get_inode(inums[j])->delete_seq > get_inode(de->inum)->delete_seq) {
            inums[j + 1] = inums[j];
            strcpy(names[j + 1], names[j]);
            j--;
        }
        inums[j + 1] = de->inum;
        strcpy(names[j + 1], de->name);
        count++;
    }

    // Return the total number of valid entries collected from the bin directory.
    return count;
}

// bin: output current contents of the Recycle Bin, each item numbered and with name, original location, size, and deleted time.
// Print "Recycle Bin is empty." if there are no items
void do_bin(void) {
    // Collect the list of bin entries sorted by deletion order.
    int inums[NUM_INODES];
    char names[NUM_INODES][MAX_NAME];
    int count = list_bin(inums, names);

    // If there are no entries in the bin, print a message and exit early.
    if (count == 0) {
        printf("Recycle Bin is empty.\n");
        return;
    }

    // Print formatted Recycle Bin contents, including name, original location, size, and deletion time.
    printf("Recycle Bin:\n");
    for (int i = 0; i < count; i++) {
        inode_t *ip = get_inode(inums[i]);
        char when[32];
        // Convert the deletion timestamp to a human-readable string for display. 
        time_t t = (time_t)ip->deleted_at;
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&t));
        if (ip->type == TYPE_DIR) { // Don't print size for directories
            printf("%d. \"%s\" | Original Location: %s | Deleted: %s\n",
                   i + 1, names[i], ip->orig_path, when);
        } else {
            printf("%d. \"%s\" | Original Location: %s | Size: %u bytes | Deleted: %s\n",
                   i + 1, names[i], ip->orig_path, ip->size, when);
        }
    }
}

// Find a bin item by name and return its inode number, or -1 if not found.
int find_bin_item(const char *arg, char *name_out) {
    int inums[NUM_INODES];
    char names[NUM_INODES][MAX_NAME];
    int count = list_bin(inums, names);

    // Linear search with matches tracker incase of multiple items with the same name.
    int found = -1;
    int matches = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], arg) == 0) {
            found = inums[i];
            matches++;
        }
    }
    // Handle multiple items by deleting
    if (matches > 1) {
        printf("Note: %d items named \"%s\" are in the Recycle Bin; using the most recent", matches, arg);
    }
    if (found != -1) strcpy(name_out, arg);
    return found;
}

// This was in the project spec: restore [name] / restore [name] [destination]
// This was in the project spec: "original parent no longer exists" and "same name already exists" cases
// restore: check the original (or given) directory still exists and has no same-named item, then move_entry() back.
int do_restore(const char *arg, const char *dest_path) {
    char name[MAX_NAME];
    
    // Find item in bin and error if not found.
    int inum = find_bin_item(arg, name);
    if (inum == -1) {
        printf("Error: \"%s\" was not found in the Recycle Bin.\n", arg);
        return 0;
    }

    // Get the inode for the found item.
    inode_t *ip = get_inode(inum);

    // Determine the target directory for restoration.
    int target;
    if (dest_path != NULL) { // User-specified destination
        target = resolve_path(dest_path);
        // If the destination path cannot be resolved or is not a directory, error out.
        if (target == -1 || get_inode(target)->type != TYPE_DIR) {
            printf("Error: destination directory \"%s\" not found.\n", dest_path);
            return 0;
        }
    } else { // Original destination
        target = (int)ip->orig_parent;
        inode_t *pp = get_inode(target);
        // If item can not be restored to its original location, print warning and error out.
        if (!bitmap_get(INODE_BITMAP_BLOCK, target) || pp->type != TYPE_DIR ||
            pp->in_bin || pp->generation != ip->orig_parent_gen) {
            printf("Error: cannot restore \"%s\": original location %s no longer exists.\n"
                   "       Use: restore \"%s\" [destination]\n", name, ip->orig_path, name);
            return 0;
        }
    }

    // If there is an existing item with the same name in the target directory, error out.
    if (dir_lookup(target, name) != -1) {
        char path[MAX_PATH];
        get_path(target, path, sizeof(path));
        printf("Error: cannot restore \"%s\": an item with that name already exists in %s.\n",
               name, path);
        return 0;
    }

    // Move the entry from the bin to the target directory.
    if (move_entry(inum, BIN_INUM, name, target, name) == -1) return 0;
    ip->in_bin = 0;
    ip->orig_parent = 0;
    ip->orig_parent_gen = 0;
    ip->deleted_at = 0;
    ip->delete_seq = 0;
    ip->orig_path[0] = '\0';

    // Successfully restored, print the full path of the target directory.
    char path[MAX_PATH];
    get_path(target, path, sizeof(path));
    printf("\"%s\" has been successfully restored to %s.\n", name, path);
    return 1;
}

// This was in Lecture 17 (Persistence Part 2), slides 19 and 25 (unlink(): link count -> 0 frees the inode and blocks)
// This was in the project spec: delete [name] and emptybin
// Permanently delete an item from the Recycle Bin by removing its directory entry, decrementing the bin's link count if it's a directory, and freeing the inode.
void delete_from_bin(int inum, const char *name) {
    inode_t *ip = get_inode(inum);
    dir_remove_entry(BIN_INUM, name, inum);
    if (ip->type == TYPE_DIR) {
        get_inode(BIN_INUM)->links--;
    }
    ip->links = 0;
    free_inode(inum);
}

// delete: find the bin item and permanently free it; print "... has been permanently deleted."
int do_delete(const char *arg) {
    char name[MAX_NAME];
    int inum = find_bin_item(arg, name);
    // If the item is not found in the bin, print an error and return.
    if (inum == -1) {
        printf("Error: \"%s\" was not found in the Recycle Bin.\n", arg);
        return 0;
    }
    delete_from_bin(inum, name);
    printf("\"%s\" has been permanently deleted.\n", name);
    return 1;
}

// emptybin: permanently free every item in the bin.
int do_emptybin(void) {
    int inums[NUM_INODES];
    char names[NUM_INODES][MAX_NAME];
    int count = list_bin(inums, names);
    // Exit if the Recycle Bin is already empty, don't update disk
    if (count == 0) {
        printf("Recycle Bin is already empty.\n");
        return 0;
    }
    for (int i = 0; i < count; i++) {
        delete_from_bin(inums[i], names[i]);
    }
    printf("Recycle Bin emptied (%d item(s) permanently deleted).\n", count);
    return 1;
}

/* =====================================================================
 *  Input parsing and the main loop
 * ===================================================================== */
// Split a line into arguments; "double quotes" keep spaces together.
// Inside quotes, \" \\ and \n are escapes. Returns the count, or -1 (too many arguments) or -2 (unterminated quote) on error.
// Split an input line into arguments, keeping "quoted text with spaces" together; return the count.
int tokenize(char *line, char **args, int max_args) {
    int count = 0;
    char *src = line;
    char *dst = line;
    while (*src) {
        // Skip leading whitespace before each argument
        while (*src == ' ' || *src == '\t') src++;
        // Break if we have reached the end of the input line
        if (*src == '\0') break;
        // Check if we have reached the maximum number of arguments allowed and return an error if exceeded
        if (count == max_args) return -1;
        args[count++] = dst;

        int in_quote = 0;
        // Process each character of the current argument, handling quotes and escape sequences
        while (*src && (in_quote || (*src != ' ' && *src != '\t'))) {
            if (*src == '"') {
                in_quote = !in_quote;
                src++;
            } else if (in_quote && *src == '\\' && src[1] != '\0') {
                src++;
                *dst++ = (*src == 'n') ? '\n' : *src;
                src++;
            } else {
                *dst++ = *src++;
            }
        }

        // If we are still inside a quote when we reach the end of the argument, return error -2
        if (in_quote) return -2;

        // Move past the delimiter character (space or tab) that ended the current argument
        if (*src) src++;
        *dst++ = '\0';
    }

    // Return the number of arguments successfully tokenized
    return count;
}

// This function checks if the number of command-line arguments provided is sufficient for the command.
// If there are fewer arguments than required, it prints a usage message and returns 0.
// Otherwise, return 1.
int need_args(int argc, int needed, const char *usage) {
    if (argc < needed) {
        printf("Usage: %s\n", usage);
        return 0;
    }
    return 1;
}

// This was in the project spec, "Input/Output Specification" (os_shell> prompt showing the current directory)
// This was in Lecture 15 (Event-based Concurrency), slide 4 (same shape as an event loop: wait for input, dispatch a handler)
// This was in Lab 9-11 (int main() layout)
// Main loop for the virtual file system shell: mount the disk, prompt for input, tokenize commands, run each command, and sync the disk after changes.
int main() {
    // Mount disk file
    mount_disk();

    // Create string for reading input and storing command arguments
    char line[MAX_LINE];    // Raw user input
    char *args[MAX_ARGS];   // 
    while (1) {
        // Show current working directory
        char path[MAX_PATH];
        get_path(cwd, path, sizeof(path));
        printf("os_shell%s> ", cwd == ROOT_INUM ? "" : path);
        fflush(stdout);

        // Read a line of input from the user and handle EOF gracefully
        if (fgets(line, sizeof(line), stdin) == NULL) {
            printf("\n");
            break;
        }

        // Remove trailing newline characters from the input line
        line[strcspn(line, "\r\n")] = '\0';

        // Tokenize the input line into individual command arguments
        int argc = tokenize(line, args, MAX_ARGS);
        // Handle bad return values from tokenize()
        if (argc == -1) { printf("Error: too many arguments.\n"); continue; }
        if (argc == -2) { printf("Error: missing closing quote.\n"); continue; }
        // If no arguments were provided, skip to the next iteration of the loop
        if (argc == 0) continue;

        // Extract the command name from the first argument
        const char *cmd = args[0];

        // Initialize the flag indicating whether any changes were made to the virtual file system
        int changed = 0;

        if (strcmp(cmd, "exit") == 0) {
            break;
        } else if (strcmp(cmd, "mkdir") == 0) {
            if (need_args(argc, 2, "mkdir [dirname]")) changed = do_mkdir(args[1]);
        } else if (strcmp(cmd, "touch") == 0) {
            if (need_args(argc, 2, "touch [filename]")) changed = do_touch(args[1]);
        } else if (strcmp(cmd, "ls") == 0) {
            do_ls(argc > 1 ? args[1] : NULL);
        } else if (strcmp(cmd, "cd") == 0) {
            do_cd(argc > 1 ? args[1] : NULL);
        } else if (strcmp(cmd, "pwd") == 0) {
            do_pwd();
        } else if (strcmp(cmd, "write") == 0) {
            if (need_args(argc, 3, "write [filename] \"text\"")) changed = do_write(args[1], args[2]);
        } else if (strcmp(cmd, "read") == 0) {
            if (need_args(argc, 2, "read [filename]")) do_read(args[1]);
        } else if (strcmp(cmd, "cp") == 0) {
            if (need_args(argc, 3, "cp [src] [dest]")) changed = do_cp(args[1], args[2]);
        } else if (strcmp(cmd, "mv") == 0) {
            if (need_args(argc, 3, "mv [src] [dest]")) changed = do_mv(args[1], args[2]);
        } else if (strcmp(cmd, "find") == 0) {
            if (need_args(argc, 2, "find [filename]")) do_find(args[1]);
        } else if (strcmp(cmd, "rm") == 0) {
            if (need_args(argc, 2, "rm [name]")) changed = do_rm(args[1]);
        } else if (strcmp(cmd, "bin") == 0) {
            do_bin();
        } else if (strcmp(cmd, "restore") == 0) {
            if (need_args(argc, 2, "restore [name] [destination]"))
                changed = do_restore(args[1], argc > 2 ? args[2] : NULL);
        } else if (strcmp(cmd, "delete") == 0) {
            if (need_args(argc, 2, "delete [name]")) changed = do_delete(args[1]);
        } else if (strcmp(cmd, "emptybin") == 0) {
            changed = do_emptybin();
        } else {
            printf("Error: unknown command \"%s\". Type 'help' for a list.\n", cmd);
        }

        // Write changes through to the virtual disk right away
        if (changed) sync_disk();
    }

    // Save the virtual file system to the disk before exiting
    printf("Saving virtual file system ... ");
    if (sync_disk() == 0) {
        printf("Done.\n");
    } else {
        printf("FAILED.\n");
    }
    return 0;
}
