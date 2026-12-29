/*
 * dev_blk_maps.h - Sony's block maps as the core sees them (ps5_hostbe.c) and the copies it keeps (dev_blk_maps.inc).
 */
#ifndef LKL_DEV_BLK_MAPS_H
#define LKL_DEV_BLK_MAPS_H

/* The place in a BFS inode for one block map: 16,384 numbers of 64 KiB blocks, i.e. 1 GiB of the file.  BFS's own store sets `changes` and `written` to 0 when it puts another
 * map here, adds 1 to `changes` when it puts a changed one here, and gives `number` a new buffer each time; its drop clears `number`. */
struct bfs_map {
    unsigned long long first, blocks;           /* the file's blocks it covers */
    unsigned int *number;                       /* NULL: no map */
    int at, type;                               /* where it lies on the disk; <= 0: nothing allocated here yet */
    unsigned int changes, written;              /* not equal: changed since it was last written to the disk */
};

/* What the maps of an open file are asked for with, or NULL. */
void *lkl_target_bfs_file(void *fp);
/* Lock the file as a read of it does, and its maps; NULL if it is gone.  Nobody changes the file's layout or looks at its maps before _unlock. */
struct bfs_map *lkl_target_bfs_lock(void *file);
void lkl_target_bfs_unlock(void *file, struct bfs_map *held);
/* While locked: make BFS hold the map that begins at block `first`, read from the disk by its own lookup, or a copy of `number`. */
void lkl_target_bfs_load(struct bfs_map *held, unsigned long long first);
void lkl_target_bfs_store(struct bfs_map *held, unsigned long long first, const unsigned int *number, int at);

struct blkc_chunk {
    unsigned int next;                          /* index + 1 */
    unsigned char b[1020];
};
struct blkc_map {
    struct blkc_map *prev, *next;
    unsigned int chunk, chunks;                 /* index + 1 of the first, 0 = no copy; their number */
    int at;                                     /* where the map lies on the disk */
};
/* A file's maps. */
struct blkc_filemaps {
    void *bfs;                                  /* lkl_target_bfs_file(); NULL = its maps can't be had */
    struct blkc_map *map;                       /* [n]; NULL = one map covers the whole file, or bfs == NULL */
    unsigned int n;
};
/* A disk's copies.  Under `lock`, a few instructions at a time, except what belongs to the thread that made `busy` 1: scratch, chunk[], free, nfree, the list. */
struct blkc_maps {
    void *lock;
    struct blkc_map *map;                       /* one per GiB of every file that has more than one; NULL = no copies */
    unsigned int nmap, nchunk;
    int ready;                                  /* chunk[] was allocated, or there is no room for it (nchunk == 0) */
    struct blkc_chunk *chunk;                   /* the packed maps */
    unsigned int free, nfree;                   /* the free chunks: index + 1 of the first */
    struct blkc_map *head, *tail;               /* the copies, most recently used first */
    unsigned int *scratch;                      /* one map, unpacked */
    unsigned int busy, seq, waiters;            /* seq: bumped and woken when `busy` ends */
};

#endif
