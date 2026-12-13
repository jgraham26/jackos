#include "fs/fat32.h"
#include "fs/vfs.h"
#include "mem/kheap.h"
#include "drivers/klog.h"
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

typedef struct {
    block_device_t *bdev;
    fat32_bpb_t     bpb;
    uint32_t        fat_start_lba;
    uint32_t        data_start_lba;
    uint32_t        sectors_per_cluster;
    uint32_t        bytes_per_sector;
    uint32_t        cluster_size;
    uint32_t        total_clusters;
    uint32_t        root_cluster;

    /* Fast allocation & 1-sector write-back FAT cache */
    uint32_t        next_free_hint;
    uint32_t        cached_fat_sec_rel;
    bool            fat_sec_dirty;
    uint8_t        *fat_sec_buf;
} fat32_fs_t;

typedef struct {
    fat32_fs_t *fs;
    uint32_t    first_cluster;
    uint32_t    file_size;
    uint8_t     attr;

    uint32_t    parent_cluster;
    uint32_t    dir_entry_offset;
    uint32_t    lfn_start_offset;

    /* Sequential cluster cursor cache (turns O(N^2) into O(1)) */
    uint32_t    cached_clus_idx;
    uint32_t    cached_clus_num;
} fat32_node_priv_t;

static const vfs_ops_t s_fat32_file_ops;
static const vfs_ops_t s_fat32_dir_ops;

/* --- Helpers: Case & String Formatting --- */

static char ascii_toupper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static char ascii_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int fat32_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        char ca = ascii_tolower(*a++);
        char cb = ascii_tolower(*b++);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    }
    return (int)(unsigned char)ascii_tolower(*a) - (int)(unsigned char)ascii_tolower(*b);
}

static uint8_t fat32_lfn_checksum(const char short_name[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + (uint8_t)short_name[i];
    }
    return sum;
}

static void fat32_format_short_name(const char raw[11], char *out) {
    int pos = 0;
    for (int i = 0; i < 8 && raw[i] != ' '; i++) {
        out[pos++] = ascii_tolower(raw[i]);
    }
    if (raw[8] != ' ') {
        out[pos++] = '.';
        for (int i = 8; i < 11 && raw[i] != ' '; i++) {
            out[pos++] = ascii_tolower(raw[i]);
        }
    }
    out[pos] = '\0';
}

static void fat32_make_short_name(const char *name, char out_83[11], bool *needs_lfn) {
    memset(out_83, ' ', 11);
    *needs_lfn = false;

    if (strcmp(name, ".") == 0) {
        out_83[0] = '.';
        return;
    }
    if (strcmp(name, "..") == 0) {
        out_83[0] = '.';
        out_83[1] = '.';
        return;
    }

    const char *dot = strrchr(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : strlen(name);
    size_t ext_len  = dot ? strlen(dot + 1) : 0;

    if (base_len > 8 || ext_len > 3 || base_len == 0) {
        *needs_lfn = true;
    }

    int j = 0;
    for (size_t i = 0; i < base_len && j < 8; i++) {
        char c = name[i];
        if (c == ' ' || c == '.') {
            *needs_lfn = true;
            continue;
        }
        if (c >= 'a' && c <= 'z') *needs_lfn = true;
        out_83[j++] = ascii_toupper(c);
    }

    if (base_len > 8) {
        out_83[6] = '~';
        out_83[7] = '1';
    }

    if (dot) {
        j = 8;
        for (size_t i = 0; i < ext_len && j < 11; i++) {
            char c = dot[1 + i];
            if (c == ' ') {
                *needs_lfn = true;
                continue;
            }
            if (c >= 'a' && c <= 'z') *needs_lfn = true;
            out_83[j++] = ascii_toupper(c);
        }
    }
}

static void fat32_extract_lfn_part(const fat32_lfn_entry_t *lfn, char *out_13) {
    uint16_t chars[13];
    memcpy(&chars[0],  lfn->name1, 5 * sizeof(uint16_t));
    memcpy(&chars[5],  lfn->name2, 6 * sizeof(uint16_t));
    memcpy(&chars[11], lfn->name3, 2 * sizeof(uint16_t));

    for (int i = 0; i < 13; i++) {
        if (chars[i] == 0x0000 || chars[i] == 0xFFFF) {
            out_13[i] = '\0';
        } else {
            out_13[i] = (chars[i] < 0x80) ? (char)chars[i] : '?';
        }
    }
}

/* --- Cached FAT Table & Cluster I/O --- */

static inline uint64_t fat32_cluster_to_lba(fat32_fs_t *fs, uint32_t cluster) {
    return (uint64_t)fs->data_start_lba + ((uint64_t)(cluster - 2) * fs->sectors_per_cluster);
}

static int fat32_read_cluster(fat32_fs_t *fs, uint32_t cluster, void *buf) {
    if (cluster < 2 || cluster >= fs->total_clusters + 2) return -EINVAL;
    return bdev_read(fs->bdev, fat32_cluster_to_lba(fs, cluster), fs->sectors_per_cluster, buf);
}

static int fat32_write_cluster(fat32_fs_t *fs, uint32_t cluster, const void *buf) {
    if (cluster < 2 || cluster >= fs->total_clusters + 2) return -EINVAL;
    return bdev_write(fs->bdev, fat32_cluster_to_lba(fs, cluster), fs->sectors_per_cluster, buf);
}

static int fat32_flush_fat_cache(fat32_fs_t *fs) {
    if (!fs->fat_sec_dirty || fs->cached_fat_sec_rel == 0xFFFFFFFF) {
        return 0;
    }

    for (uint8_t f = 0; f < fs->bpb.num_fats; f++) {
        uint32_t lba = fs->fat_start_lba + (f * fs->bpb.fat_size_32) + fs->cached_fat_sec_rel;
        if (bdev_write(fs->bdev, lba, 1, fs->fat_sec_buf) != 0) {
            return -EIO;
        }
    }

    fs->fat_sec_dirty = false;
    return 0;
}

static int fat32_load_fat_sector(fat32_fs_t *fs, uint32_t fat_sec_rel) {
    if (fs->cached_fat_sec_rel == fat_sec_rel) {
        return 0;
    }

    if (fat32_flush_fat_cache(fs) != 0) {
        return -EIO;
    }

    if (bdev_read(fs->bdev, fs->fat_start_lba + fat_sec_rel, 1, fs->fat_sec_buf) != 0) {
        fs->cached_fat_sec_rel = 0xFFFFFFFF;
        return -EIO;
    }

    fs->cached_fat_sec_rel = fat_sec_rel;
    return 0;
}

static uint32_t fat32_get_next_cluster(fat32_fs_t *fs, uint32_t cluster) {
    uint32_t fat_offset  = cluster * 4;
    uint32_t fat_sec_rel = fat_offset / fs->bytes_per_sector;
    uint32_t ent_offset  = fat_offset % fs->bytes_per_sector;

    if (fat32_load_fat_sector(fs, fat_sec_rel) != 0) {
        return FAT32_EOC;
    }

    return (*(uint32_t *)(fs->fat_sec_buf + ent_offset)) & 0x0FFFFFFF;
}

static int fat32_set_next_cluster(fat32_fs_t *fs, uint32_t cluster, uint32_t value) {
    uint32_t fat_offset  = cluster * 4;
    uint32_t fat_sec_rel = fat_offset / fs->bytes_per_sector;
    uint32_t ent_offset  = fat_offset % fs->bytes_per_sector;

    if (fat32_load_fat_sector(fs, fat_sec_rel) != 0) {
        return -EIO;
    }

    uint32_t *entry = (uint32_t *)(fs->fat_sec_buf + ent_offset);
    *entry = (*entry & 0xF0000000) | (value & 0x0FFFFFFF);
    fs->fat_sec_dirty = true;
    return 0;
}

static uint32_t fat32_alloc_cluster(fat32_fs_t *fs, uint32_t prev_cluster, bool zero_cluster) {
    uint32_t max_clus = fs->total_clusters + 2;
    if (max_clus <= 2) return 0;

    uint32_t start_clus = (fs->next_free_hint >= 2 && fs->next_free_hint < max_clus)
                          ? fs->next_free_hint : 2;
    uint32_t entries_per_sector = fs->bytes_per_sector / 4;

    /* Two passes: [start_clus .. max_clus) then wrap around [2 .. start_clus) */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t begin = (pass == 0) ? start_clus : 2;
        uint32_t end   = (pass == 0) ? max_clus   : start_clus;

        for (uint32_t clus = begin; clus < end; ) {
            uint32_t sec_rel = clus / entries_per_sector;
            uint32_t idx_in_sec = clus % entries_per_sector;

            if (fat32_load_fat_sector(fs, sec_rel) != 0) {
                return 0;
            }

            uint32_t *entries = (uint32_t *)fs->fat_sec_buf;
            for (; idx_in_sec < entries_per_sector && clus < end; idx_in_sec++, clus++) {
                if ((entries[idx_in_sec] & 0x0FFFFFFF) == FAT32_FREE_CLUSTER) {
                    entries[idx_in_sec] = (entries[idx_in_sec] & 0xF0000000) | 0x0FFFFFFF;
                    fs->fat_sec_dirty = true;
                    fs->next_free_hint = (clus + 1 < max_clus) ? (clus + 1) : 2;

                    if (prev_cluster >= 2) {
                        fat32_set_next_cluster(fs, prev_cluster, clus);
                    }

                    if (zero_cluster) {
                        uint8_t *zero_buf = (uint8_t *)kmalloc(fs->cluster_size);
                        if (zero_buf) {
                            memset(zero_buf, 0, fs->cluster_size);
                            fat32_write_cluster(fs, clus, zero_buf);
                            kfree(zero_buf);
                        }
                    }
                    return clus;
                }
            }
        }
    }

    return 0; /* Disk full */
}

static void fat32_free_cluster_chain(fat32_fs_t *fs, uint32_t start_cluster) {
    uint32_t clus = start_cluster;
    while (clus >= 2 && clus < FAT32_EOC) {
        uint32_t next = fat32_get_next_cluster(fs, clus);
        fat32_set_next_cluster(fs, clus, FAT32_FREE_CLUSTER);
        if (clus < fs->next_free_hint) {
            fs->next_free_hint = clus;
        }
        clus = next;
    }
    fat32_flush_fat_cache(fs);
}

/* --- Directory Entry Helpers --- */

static uint32_t fat32_entry_first_cluster(const fat32_dir_entry_t *ent) {
    return ((uint32_t)ent->fst_clus_hi << 16) | (uint32_t)ent->fst_clus_lo;
}

static void fat32_entry_set_cluster(fat32_dir_entry_t *ent, uint32_t cluster) {
    ent->fst_clus_hi = (uint16_t)((cluster >> 16) & 0xFFFF);
    ent->fst_clus_lo = (uint16_t)(cluster & 0xFFFF);
}

static int fat32_sync_node_dirent(fat32_node_priv_t *priv) {
    if (!priv || priv->parent_cluster < 2) return 0;

    fat32_fs_t *fs = priv->fs;
    uint32_t clus_idx = priv->dir_entry_offset / fs->cluster_size;
    uint32_t byte_off = priv->dir_entry_offset % fs->cluster_size;

    uint32_t clus = priv->parent_cluster;
    for (uint32_t i = 0; i < clus_idx && clus >= 2 && clus < FAT32_EOC; i++) {
        clus = fat32_get_next_cluster(fs, clus);
    }
    if (clus < 2 || clus >= FAT32_EOC) return -EIO;

    uint8_t *buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!buf) return -ENOMEM;

    if (fat32_read_cluster(fs, clus, buf) != 0) {
        kfree(buf);
        return -EIO;
    }

    fat32_dir_entry_t *ent = (fat32_dir_entry_t *)(buf + byte_off);
    ent->file_size = (priv->attr & FAT32_ATTR_DIRECTORY) ? 0 : priv->file_size;
    fat32_entry_set_cluster(ent, priv->first_cluster);

    int res = fat32_write_cluster(fs, clus, buf);
    kfree(buf);
    return res;
}

static vfs_node_t *fat32_create_vfs_node(fat32_fs_t *fs, const char *name,
                                         const fat32_dir_entry_t *ent,
                                         uint32_t parent_cluster,
                                         uint32_t dir_entry_offset,
                                         uint32_t lfn_start_offset) {
    vfs_node_t *node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    fat32_node_priv_t *priv = (fat32_node_priv_t *)kmalloc(sizeof(fat32_node_priv_t));
    if (!node || !priv) {
        if (node) kfree(node);
        if (priv) kfree(priv);
        return NULL;
    }

    memset(node, 0, sizeof(vfs_node_t));
    memset(priv, 0, sizeof(fat32_node_priv_t));
    strncpy(node->name, name, sizeof(node->name) - 1);
    node->name[sizeof(node->name) - 1] = '\0';

    uint32_t first_clus = fat32_entry_first_cluster(ent);
    node->inode = first_clus ? first_clus : ((parent_cluster << 12) ^ dir_entry_offset);
    node->size  = (ent->attr & FAT32_ATTR_DIRECTORY) ? 0 : ent->file_size;

    priv->fs               = fs;
    priv->first_cluster    = first_clus;
    priv->file_size        = ent->file_size;
    priv->attr             = ent->attr;
    priv->parent_cluster   = parent_cluster;
    priv->dir_entry_offset = dir_entry_offset;
    priv->lfn_start_offset = lfn_start_offset;
    node->priv             = priv;

    if (ent->attr & FAT32_ATTR_DIRECTORY) {
        node->flags = VFS_DIRECTORY;
        node->ops   = (vfs_ops_t *)&s_fat32_dir_ops;
    } else {
        node->flags = VFS_FILE;
        node->ops   = (vfs_ops_t *)&s_fat32_file_ops;
    }

    return node;
}

/* --- VFS File Operations --- */

static int64_t fat32_node_read(vfs_file_t *file, void *buf, size_t count) {
    if (!file || !file->node || !file->node->priv || !buf || count == 0) return 0;

    fat32_node_priv_t *priv = (fat32_node_priv_t *)file->node->priv;
    fat32_fs_t *fs = priv->fs;

    if (file->offset >= priv->file_size) return 0;
    if (file->offset + count > priv->file_size) {
        count = priv->file_size - file->offset;
    }
    if (count == 0 || priv->first_cluster < 2) return 0;

    uint32_t target_clus_idx = (uint32_t)(file->offset / fs->cluster_size);
    uint32_t offset_in_clus  = (uint32_t)(file->offset % fs->cluster_size);

    uint32_t clus = priv->first_cluster;
    uint32_t cur_idx = 0;
    if (priv->cached_clus_num >= 2 && target_clus_idx >= priv->cached_clus_idx) {
        clus = priv->cached_clus_num;
        cur_idx = priv->cached_clus_idx;
    }

    while (cur_idx < target_clus_idx && clus >= 2 && clus < FAT32_EOC) {
        clus = fat32_get_next_cluster(fs, clus);
        cur_idx++;
    }

    uint8_t *clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!clus_buf) return -ENOMEM;

    uint8_t *dst = (uint8_t *)buf;
    size_t bytes_read = 0;

    while (bytes_read < count && clus >= 2 && clus < FAT32_EOC) {
        if (fat32_read_cluster(fs, clus, clus_buf) != 0) {
            kfree(clus_buf);
            return bytes_read > 0 ? (int64_t)bytes_read : -EIO;
        }

        priv->cached_clus_idx = cur_idx;
        priv->cached_clus_num = clus;

        size_t to_copy = fs->cluster_size - offset_in_clus;
        if (to_copy > (count - bytes_read)) {
            to_copy = count - bytes_read;
        }

        memcpy(dst + bytes_read, clus_buf + offset_in_clus, to_copy);
        bytes_read   += to_copy;
        file->offset += to_copy;

        offset_in_clus = 0;
        if (bytes_read < count) {
            clus = fat32_get_next_cluster(fs, clus);
            cur_idx++;
        }
    }

    kfree(clus_buf);
    return (int64_t)bytes_read;
}

static int64_t fat32_node_write(vfs_file_t *file, const void *buf, size_t count) {
    if (!file || !file->node || !file->node->priv || !buf || count == 0) return 0;

    fat32_node_priv_t *priv = (fat32_node_priv_t *)file->node->priv;
    fat32_fs_t *fs = priv->fs;

    if (priv->attr & FAT32_ATTR_READ_ONLY) return -EACCES;

    uint32_t target_clus_idx = (uint32_t)(file->offset / fs->cluster_size);
    uint32_t offset_in_clus  = (uint32_t)(file->offset % fs->cluster_size);

    /* Ensure at least cluster 0 is allocated */
    if (priv->first_cluster < 2) {
        uint32_t first = fat32_alloc_cluster(fs, 0, false);
        if (!first) return -ENOSPC;
        priv->first_cluster   = first;
        priv->cached_clus_idx = 0;
        priv->cached_clus_num = first;
    }

    /* Resume from cached sequential cursor if possible, otherwise walk from start */
    uint32_t clus = priv->first_cluster;
    uint32_t cur_idx = 0;
    if (priv->cached_clus_num >= 2 && target_clus_idx >= priv->cached_clus_idx) {
        clus = priv->cached_clus_num;
        cur_idx = priv->cached_clus_idx;
    }

    while (cur_idx < target_clus_idx) {
        uint32_t next = fat32_get_next_cluster(fs, clus);
        if (next < 2 || next >= FAT32_EOC) {
            next = fat32_alloc_cluster(fs, clus, false);
            if (!next) {
                fat32_flush_fat_cache(fs);
                return -ENOSPC;
            }
        }
        clus = next;
        cur_idx++;
    }

    uint8_t *clus_buf = NULL;
    const uint8_t *src = (const uint8_t *)buf;
    size_t bytes_written = 0;

    while (bytes_written < count) {
        size_t remaining = count - bytes_written;

        /* Fast path: cluster-aligned write of 1 or more contiguous clusters */
        if (offset_in_clus == 0 && remaining >= fs->cluster_size) {
            uint32_t max_full_clusters = (uint32_t)(remaining / fs->cluster_size);
            uint32_t run_clusters = 1;
            uint32_t tail_clus = clus;
            uint32_t next_after_run = 0;

            while (run_clusters < max_full_clusters) {
                uint32_t next = fat32_get_next_cluster(fs, tail_clus);
                if (next < 2 || next >= FAT32_EOC) {
                    next = fat32_alloc_cluster(fs, tail_clus, false);
                    if (!next) break;
                }
                if (next != tail_clus + 1) {
                    /* Discontiguous cluster: stop batch here and use `next` in next iteration */
                    next_after_run = next;
                    break;
                }
                tail_clus = next;
                run_clusters++;
            }

            size_t run_bytes = (size_t)run_clusters * fs->cluster_size;
            uint32_t total_sectors = run_clusters * fs->sectors_per_cluster;

            if (bdev_write(fs->bdev, fat32_cluster_to_lba(fs, clus),
                           total_sectors, src + bytes_written) != 0) {
                if (clus_buf) kfree(clus_buf);
                fat32_flush_fat_cache(fs);
                return bytes_written > 0 ? (int64_t)bytes_written : -EIO;
            }

            priv->cached_clus_idx = cur_idx + run_clusters - 1;
            priv->cached_clus_num = tail_clus;

            bytes_written += run_bytes;
            file->offset  += run_bytes;

            if (file->offset > priv->file_size) {
                priv->file_size  = (uint32_t)file->offset;
                file->node->size = priv->file_size;
            }

            if (bytes_written < count) {
                if (next_after_run >= 2 && next_after_run < FAT32_EOC) {
                    clus = next_after_run;
                } else {
                    uint32_t next = fat32_get_next_cluster(fs, tail_clus);
                    if (next < 2 || next >= FAT32_EOC) {
                        next = fat32_alloc_cluster(fs, tail_clus, false);
                        if (!next) break;
                    }
                    clus = next;
                }
                cur_idx += run_clusters;
            }
            continue;
        }

        /* Slow path: partial head or tail cluster requiring a bounce buffer */
        if (!clus_buf) {
            clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
            if (!clus_buf) {
                fat32_flush_fat_cache(fs);
                return bytes_written > 0 ? (int64_t)bytes_written : -ENOMEM;
            }
        }

        size_t to_copy = fs->cluster_size - offset_in_clus;
        if (to_copy > remaining) {
            to_copy = remaining;
        }

        /* Read-modify-write only if overwriting existing file data */
        if (file->offset < priv->file_size) {
            if (fat32_read_cluster(fs, clus, clus_buf) != 0) {
                kfree(clus_buf);
                fat32_flush_fat_cache(fs);
                return bytes_written > 0 ? (int64_t)bytes_written : -EIO;
            }
        } else {
            memset(clus_buf, 0, fs->cluster_size);
        }

        memcpy(clus_buf + offset_in_clus, src + bytes_written, to_copy);

        if (fat32_write_cluster(fs, clus, clus_buf) != 0) {
            kfree(clus_buf);
            fat32_flush_fat_cache(fs);
            return bytes_written > 0 ? (int64_t)bytes_written : -EIO;
        }

        priv->cached_clus_idx = cur_idx;
        priv->cached_clus_num = clus;

        bytes_written += to_copy;
        file->offset  += to_copy;
        offset_in_clus = 0;

        if (file->offset > priv->file_size) {
            priv->file_size  = (uint32_t)file->offset;
            file->node->size = priv->file_size;
        }

        if (bytes_written < count) {
            uint32_t next = fat32_get_next_cluster(fs, clus);
            if (next < 2 || next >= FAT32_EOC) {
                next = fat32_alloc_cluster(fs, clus, false);
                if (!next) break;
            }
            clus = next;
            cur_idx++;
        }
    }

    if (clus_buf) kfree(clus_buf);
    fat32_flush_fat_cache(fs);
    fat32_sync_node_dirent(priv);
    return (int64_t)bytes_written;
}

static int fat32_node_truncate(vfs_node_t *node, uint64_t length) {
    if (!node || !node->priv) return -EINVAL;
    if (node->flags & VFS_DIRECTORY) return -EISDIR;

    fat32_node_priv_t *priv = (fat32_node_priv_t *)node->priv;
    fat32_fs_t *fs = priv->fs;

    if (length == 0) {
        if (priv->first_cluster >= 2) {
            fat32_free_cluster_chain(fs, priv->first_cluster);
            priv->first_cluster = 0;
        }
        priv->cached_clus_idx = 0;
        priv->cached_clus_num = 0;
        priv->file_size = 0;
        node->size = 0;
        return fat32_sync_node_dirent(priv);
    }

    priv->file_size = (uint32_t)length;
    node->size = length;
    return fat32_sync_node_dirent(priv);
}

/* --- VFS Directory Operations --- */

static vfs_node_t *fat32_dir_scan(vfs_node_t *dir, const char *target_name,
                                  uint64_t target_index, vfs_dirent_t *out_dirent) {
    if (!dir || !dir->priv) return NULL;
    fat32_node_priv_t *priv = (fat32_node_priv_t *)dir->priv;
    fat32_fs_t *fs = priv->fs;

    uint8_t *clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!clus_buf) return NULL;

    char lfn_buf[260];
    memset(lfn_buf, 0, sizeof(lfn_buf));
    bool has_lfn = false;
    uint32_t lfn_start_off = 0;

    uint32_t clus = priv->first_cluster;
    uint32_t byte_offset = 0;
    uint64_t current_idx = 0;

    while (clus >= 2 && clus < FAT32_EOC) {
        if (fat32_read_cluster(fs, clus, clus_buf) != 0) break;

        for (uint32_t off = 0; off < fs->cluster_size; off += sizeof(fat32_dir_entry_t), byte_offset += sizeof(fat32_dir_entry_t)) {
            fat32_dir_entry_t *ent = (fat32_dir_entry_t *)(clus_buf + off);
            uint8_t first_byte = (uint8_t)ent->name[0];

            if (first_byte == 0x00) {
                kfree(clus_buf);
                return NULL;
            }

            if (first_byte == 0xE5) {
                has_lfn = false;
                memset(lfn_buf, 0, sizeof(lfn_buf));
                continue;
            }

            if (ent->attr == FAT32_ATTR_LFN) {
                fat32_lfn_entry_t *lfn = (fat32_lfn_entry_t *)ent;
                uint8_t seq = lfn->order & 0x1F;
                if (lfn->order & 0x40) {
                    memset(lfn_buf, 0, sizeof(lfn_buf));
                    lfn_start_off = byte_offset;
                    has_lfn = true;
                }
                if (seq >= 1 && seq <= 20) {
                    char part[13];
                    fat32_extract_lfn_part(lfn, part);
                    size_t pos = (size_t)(seq - 1) * 13;
                    if (pos + 13 < sizeof(lfn_buf)) {
                        memcpy(lfn_buf + pos, part, 13);
                    }
                }
                continue;
            }

            if (ent->attr & FAT32_ATTR_VOLUME_ID) {
                has_lfn = false;
                continue;
            }

            char short_name[16];
            fat32_format_short_name(ent->name, short_name);

            const char *resolved_name = (has_lfn && lfn_buf[0] != '\0') ? lfn_buf : short_name;
            uint32_t entry_lfn_start = has_lfn ? lfn_start_off : byte_offset;

            if (target_name) {
                if (fat32_strcasecmp(resolved_name, target_name) == 0 ||
                    fat32_strcasecmp(short_name, target_name) == 0) {
                    vfs_node_t *res = fat32_create_vfs_node(fs, resolved_name, ent,
                                                            priv->first_cluster,
                                                            byte_offset, entry_lfn_start);
                    if (res) res->parent = dir;
                    kfree(clus_buf);
                    return res;
                }
            } else if (out_dirent) {
                if (current_idx == target_index) {
                    strncpy(out_dirent->name, resolved_name, sizeof(out_dirent->name) - 1);
                    out_dirent->name[sizeof(out_dirent->name) - 1] = '\0';
                    uint32_t fc = fat32_entry_first_cluster(ent);
                    out_dirent->inode = fc ? fc : ((priv->first_cluster << 12) ^ byte_offset);
                    out_dirent->type  = (ent->attr & FAT32_ATTR_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
                    kfree(clus_buf);
                    return (vfs_node_t *)1;
                }
                current_idx++;
            }

            has_lfn = false;
            memset(lfn_buf, 0, sizeof(lfn_buf));
        }

        clus = fat32_get_next_cluster(fs, clus);
    }

    kfree(clus_buf);
    return NULL;
}

static vfs_node_t *fat32_node_lookup(vfs_node_t *parent, const char *name) {
    return fat32_dir_scan(parent, name, 0, NULL);
}

static int fat32_node_readdir(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out) {
    return fat32_dir_scan(dir, NULL, index, out) ? 0 : -1;
}

static int fat32_alloc_dir_slots(fat32_fs_t *fs, uint32_t dir_clus, uint32_t num_slots, uint32_t *out_byte_offset) {
    uint8_t *clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!clus_buf) return -ENOMEM;

    uint32_t clus = dir_clus;
    uint32_t prev_clus = 0;
    uint32_t byte_offset = 0;
    uint32_t free_run = 0;
    uint32_t run_start_offset = 0;

    while (clus >= 2 && clus < FAT32_EOC) {
        if (fat32_read_cluster(fs, clus, clus_buf) != 0) {
            kfree(clus_buf);
            return -EIO;
        }

        for (uint32_t off = 0; off < fs->cluster_size; off += sizeof(fat32_dir_entry_t), byte_offset += sizeof(fat32_dir_entry_t)) {
            uint8_t fb = clus_buf[off];
            if (fb == 0x00 || fb == 0xE5) {
                if (free_run == 0) run_start_offset = byte_offset;
                free_run++;
                if (free_run == num_slots) {
                    *out_byte_offset = run_start_offset;
                    kfree(clus_buf);
                    return 0;
                }
            } else {
                free_run = 0;
            }
        }

        prev_clus = clus;
        clus = fat32_get_next_cluster(fs, clus);
    }

    uint32_t new_clus = fat32_alloc_cluster(fs, prev_clus, true);
    fat32_flush_fat_cache(fs);
    kfree(clus_buf);
    if (!new_clus) return -ENOSPC;

    *out_byte_offset = (free_run > 0) ? run_start_offset : byte_offset;
    return 0;
}

static int fat32_write_dir_entries(fat32_fs_t *fs, uint32_t dir_clus, uint32_t start_byte_offset,
                                   const char *name, const fat32_dir_entry_t *short_ent, bool needs_lfn) {
    size_t name_len = strlen(name);
    uint32_t lfn_count = needs_lfn ? (uint32_t)((name_len + 12) / 13) : 0;
    uint32_t total_slots = lfn_count + 1;

    fat32_dir_entry_t *slots = (fat32_dir_entry_t *)kmalloc(total_slots * sizeof(fat32_dir_entry_t));
    if (!slots) return -ENOMEM;
    memset(slots, 0, total_slots * sizeof(fat32_dir_entry_t));

    uint8_t cksum = fat32_lfn_checksum(short_ent->name);

    for (uint32_t i = 0; i < lfn_count; i++) {
        uint32_t seq = lfn_count - i;
        fat32_lfn_entry_t *lfn = (fat32_lfn_entry_t *)&slots[i];
        lfn->order    = (uint8_t)(seq | ((i == 0) ? 0x40 : 0x00));
        lfn->attr     = FAT32_ATTR_LFN;
        lfn->checksum = cksum;

        uint16_t u16[13];
        size_t base = (seq - 1) * 13;
        for (size_t k = 0; k < 13; k++) {
            if (base + k < name_len) {
                u16[k] = (uint8_t)name[base + k];
            } else if (base + k == name_len) {
                u16[k] = 0x0000;
            } else {
                u16[k] = 0xFFFF;
            }
        }
        memcpy(lfn->name1, &u16[0],  5 * sizeof(uint16_t));
        memcpy(lfn->name2, &u16[5],  6 * sizeof(uint16_t));
        memcpy(lfn->name3, &u16[11], 2 * sizeof(uint16_t));
    }

    memcpy(&slots[lfn_count], short_ent, sizeof(fat32_dir_entry_t));

    uint8_t *clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!clus_buf) {
        kfree(slots);
        return -ENOMEM;
    }

    uint32_t cur_offset = start_byte_offset;
    for (uint32_t s = 0; s < total_slots; s++, cur_offset += sizeof(fat32_dir_entry_t)) {
        uint32_t clus_idx = cur_offset / fs->cluster_size;
        uint32_t off_in_clus = cur_offset % fs->cluster_size;

        uint32_t clus = dir_clus;
        for (uint32_t c = 0; c < clus_idx && clus >= 2 && clus < FAT32_EOC; c++) {
            clus = fat32_get_next_cluster(fs, clus);
        }
        if (clus < 2 || clus >= FAT32_EOC) {
            kfree(clus_buf);
            kfree(slots);
            return -EIO;
        }

        fat32_read_cluster(fs, clus, clus_buf);
        memcpy(clus_buf + off_in_clus, &slots[s], sizeof(fat32_dir_entry_t));
        fat32_write_cluster(fs, clus, clus_buf);
    }

    kfree(clus_buf);
    kfree(slots);
    return 0;
}

static vfs_node_t *fat32_node_create(vfs_node_t *parent, const char *name, uint32_t mode) {
    (void)mode;
    if (!parent || !parent->priv || !name || name[0] == '\0') return NULL;
    fat32_node_priv_t *ppriv = (fat32_node_priv_t *)parent->priv;
    fat32_fs_t *fs = ppriv->fs;

    char short_83[11];
    bool needs_lfn = false;
    fat32_make_short_name(name, short_83, &needs_lfn);

    uint32_t lfn_count = needs_lfn ? (uint32_t)((strlen(name) + 12) / 13) : 0;
    uint32_t start_offset = 0;
    if (fat32_alloc_dir_slots(fs, ppriv->first_cluster, lfn_count + 1, &start_offset) != 0) {
        return NULL;
    }

    fat32_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    memcpy(ent.name, short_83, 11);
    ent.attr = FAT32_ATTR_ARCHIVE;

    if (fat32_write_dir_entries(fs, ppriv->first_cluster, start_offset, name, &ent, needs_lfn) != 0) {
        return NULL;
    }

    uint32_t dirent_off = start_offset + (lfn_count * sizeof(fat32_dir_entry_t));
    vfs_node_t *node = fat32_create_vfs_node(fs, name, &ent, ppriv->first_cluster, dirent_off, start_offset);
    if (node) node->parent = parent;
    return node;
}

static int fat32_node_mkdir(vfs_node_t *parent, const char *name, uint32_t mode) {
    (void)mode;
    if (!parent || !parent->priv || !name || name[0] == '\0') return -EINVAL;
    fat32_node_priv_t *ppriv = (fat32_node_priv_t *)parent->priv;
    fat32_fs_t *fs = ppriv->fs;

    uint32_t new_clus = fat32_alloc_cluster(fs, 0, true);
    if (!new_clus) return -ENOSPC;
    fat32_flush_fat_cache(fs);

    uint8_t *dir_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!dir_buf) {
        fat32_free_cluster_chain(fs, new_clus);
        return -ENOMEM;
    }
    memset(dir_buf, 0, fs->cluster_size);

    fat32_dir_entry_t *dot = (fat32_dir_entry_t *)dir_buf;
    memset(dot->name, ' ', 11);
    dot->name[0] = '.';
    dot->attr    = FAT32_ATTR_DIRECTORY;
    fat32_entry_set_cluster(dot, new_clus);

    fat32_dir_entry_t *dotdot = (fat32_dir_entry_t *)(dir_buf + sizeof(fat32_dir_entry_t));
    memset(dotdot->name, ' ', 11);
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    dotdot->attr    = FAT32_ATTR_DIRECTORY;
    uint32_t parent_dotdot_clus = (ppriv->first_cluster == fs->root_cluster) ? 0 : ppriv->first_cluster;
    fat32_entry_set_cluster(dotdot, parent_dotdot_clus);

    fat32_write_cluster(fs, new_clus, dir_buf);
    kfree(dir_buf);

    char short_83[11];
    bool needs_lfn = false;
    fat32_make_short_name(name, short_83, &needs_lfn);

    uint32_t lfn_count = needs_lfn ? (uint32_t)((strlen(name) + 12) / 13) : 0;
    uint32_t start_offset = 0;
    if (fat32_alloc_dir_slots(fs, ppriv->first_cluster, lfn_count + 1, &start_offset) != 0) {
        fat32_free_cluster_chain(fs, new_clus);
        return -ENOSPC;
    }

    fat32_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    memcpy(ent.name, short_83, 11);
    ent.attr = FAT32_ATTR_DIRECTORY;
    fat32_entry_set_cluster(&ent, new_clus);

    return fat32_write_dir_entries(fs, ppriv->first_cluster, start_offset, name, &ent, needs_lfn);
}

static int fat32_mark_entries_deleted(fat32_fs_t *fs, uint32_t dir_clus, uint32_t start_off, uint32_t end_off) {
    uint8_t *clus_buf = (uint8_t *)kmalloc(fs->cluster_size);
    if (!clus_buf) return -ENOMEM;

    for (uint32_t off = start_off; off <= end_off; off += sizeof(fat32_dir_entry_t)) {
        uint32_t clus_idx = off / fs->cluster_size;
        uint32_t in_clus  = off % fs->cluster_size;

        uint32_t clus = dir_clus;
        for (uint32_t c = 0; c < clus_idx && clus >= 2 && clus < FAT32_EOC; c++) {
            clus = fat32_get_next_cluster(fs, clus);
        }
        if (clus < 2 || clus >= FAT32_EOC) break;

        fat32_read_cluster(fs, clus, clus_buf);
        clus_buf[in_clus] = 0xE5;
        fat32_write_cluster(fs, clus, clus_buf);
    }

    kfree(clus_buf);
    return 0;
}

static int fat32_node_unlink(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    vfs_node_t *target = fat32_node_lookup(parent, name);
    if (!target) return -ENOENT;

    if (target->flags & VFS_DIRECTORY) {
        kfree(target->priv);
        kfree(target);
        return -EISDIR;
    }

    fat32_node_priv_t *tpriv = (fat32_node_priv_t *)target->priv;
    fat32_fs_t *fs = tpriv->fs;

    if (tpriv->first_cluster >= 2) {
        fat32_free_cluster_chain(fs, tpriv->first_cluster);
    }
    int err = fat32_mark_entries_deleted(fs, tpriv->parent_cluster, tpriv->lfn_start_offset, tpriv->dir_entry_offset);

    kfree(tpriv);
    kfree(target);
    return err;
}

static int fat32_node_rmdir(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    vfs_node_t *target = fat32_node_lookup(parent, name);
    if (!target) return -ENOENT;

    if (!(target->flags & VFS_DIRECTORY)) {
        kfree(target->priv);
        kfree(target);
        return -ENOTDIR;
    }

    vfs_dirent_t de;
    for (uint64_t idx = 0; fat32_node_readdir(target, idx, &de) == 0; idx++) {
        if (strcmp(de.name, ".") != 0 && strcmp(de.name, "..") != 0) {
            kfree(target->priv);
            kfree(target);
            return -ENOTEMPTY;
        }
    }

    fat32_node_priv_t *tpriv = (fat32_node_priv_t *)target->priv;
    fat32_fs_t *fs = tpriv->fs;

    if (tpriv->first_cluster >= 2) {
        fat32_free_cluster_chain(fs, tpriv->first_cluster);
    }
    int err = fat32_mark_entries_deleted(fs, tpriv->parent_cluster, tpriv->lfn_start_offset, tpriv->dir_entry_offset);

    kfree(tpriv);
    kfree(target);
    return err;
}

/* --- Operation Tables & Mount --- */

static const vfs_ops_t s_fat32_file_ops = {
    .read     = fat32_node_read,
    .write    = fat32_node_write,
    .truncate = fat32_node_truncate,
};

static const vfs_ops_t s_fat32_dir_ops = {
    .lookup   = fat32_node_lookup,
    .readdir  = fat32_node_readdir,
    .create   = fat32_node_create,
    .mkdir    = fat32_node_mkdir,
    .unlink   = fat32_node_unlink,
    .rmdir    = fat32_node_rmdir,
};

vfs_node_t *fat32_mount(block_device_t *bdev) {
    if (!bdev) return NULL;

    uint8_t boot_sec[512];
    if (bdev_read(bdev, 0, 1, boot_sec) != 0) {
        return NULL;
    }

    if (boot_sec[510] != 0x55 || boot_sec[511] != 0xAA) {
        klog_printf("[FAT32] Invalid boot sector signature\n");
        return NULL;
    }

    fat32_bpb_t *bpb = (fat32_bpb_t *)boot_sec;
    if (bpb->bytes_per_sector == 0 || bpb->sectors_per_cluster == 0 || bpb->fat_size_32 == 0) {
        klog_printf("[FAT32] Not a valid FAT32 BPB\n");
        return NULL;
    }

    fat32_fs_t *fs = (fat32_fs_t *)kmalloc(sizeof(fat32_fs_t));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(fat32_fs_t));

    fs->bdev                = bdev;
    memcpy(&fs->bpb, bpb, sizeof(fat32_bpb_t));
    fs->bytes_per_sector    = bpb->bytes_per_sector;
    fs->sectors_per_cluster = bpb->sectors_per_cluster;
    fs->cluster_size        = fs->bytes_per_sector * fs->sectors_per_cluster;
    fs->fat_start_lba       = bpb->reserved_sector_count;
    fs->data_start_lba      = bpb->reserved_sector_count + (bpb->num_fats * bpb->fat_size_32);
    fs->root_cluster        = bpb->root_cluster;

    uint32_t total_sectors = bpb->total_sectors_16 ? bpb->total_sectors_16 : bpb->total_sectors_32;
    if (total_sectors <= fs->data_start_lba) {
        klog_printf("[FAT32] Invalid BPB sector counts (total=%u, data_start=%u)\n",
                    total_sectors, fs->data_start_lba);
        kfree(fs);
        return NULL;
    }
    uint32_t data_sectors  = total_sectors - fs->data_start_lba;
    fs->total_clusters     = data_sectors / fs->sectors_per_cluster;

    fs->next_free_hint     = 2;
    fs->cached_fat_sec_rel = 0xFFFFFFFF;
    fs->fat_sec_dirty      = false;
    fs->fat_sec_buf        = (uint8_t *)kmalloc(fs->bytes_per_sector);
    if (!fs->fat_sec_buf) {
        kfree(fs);
        return NULL;
    }

    fat32_dir_entry_t root_ent;
    memset(&root_ent, 0, sizeof(root_ent));
    root_ent.attr = FAT32_ATTR_DIRECTORY;
    fat32_entry_set_cluster(&root_ent, fs->root_cluster);

    vfs_node_t *root_node = fat32_create_vfs_node(fs, "/", &root_ent, 0, 0, 0);
    if (!root_node) {
        kfree(fs->fat_sec_buf);
        kfree(fs);
        return NULL;
    }
    root_node->parent = root_node;

    klog_printf("[FAT32] Mounted volume (cluster_size=%u, total_clusters=%u, root_cluster=%u)\n",
                fs->cluster_size, fs->total_clusters, fs->root_cluster);
    return root_node;
}