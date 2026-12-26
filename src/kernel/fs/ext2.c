#include <stdbool.h>
#include "fs/ext2.h"
#include "fs/vfs.h"
#include "mem/kheap.h"
#include "drivers/klog.h"
#include "sched/spinlock.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

typedef struct {
    spinlock_t         lock;
    block_device_t    *bdev;
    ext2_superblock_t  sb;
    uint32_t           block_size;
    uint32_t           sectors_per_block;
    uint32_t           block_groups_count;
    ext2_group_desc_t *bgdt;
    uint32_t           inode_size;

    /* 1-block write-back block bitmap cache & deferred BGDT sync */
    uint32_t           cached_bitmap_blk;
    bool               bitmap_dirty;
    uint8_t           *bitmap_buf;
    bool               bgdt_dirty;
    uint32_t           last_alloc_group;

    /* 1-block write-back indirect pointer table caches */
    uint32_t           cached_ind_blk;
    bool               ind_dirty;
    uint32_t          *ind_buf;

    uint32_t           cached_dind_blk;
    uint32_t          *dind_buf;
} ext2_fs_t;

typedef struct {
    ext2_fs_t   *fs;
    uint32_t     ino;
    ext2_inode_t inode;
} ext2_node_priv_t;

static const vfs_ops_t s_ext2_file_ops;
static const vfs_ops_t s_ext2_dir_ops;

/* --- Low-Level Block & Metadata Cache Helpers --- */

static int ext2_read_block(ext2_fs_t *fs, uint32_t block_num, void *buf) {
    if (!block_num) {
        memset(buf, 0, fs->block_size);
        return 0;
    }
    uint64_t lba = (uint64_t)block_num * fs->sectors_per_block;
    return bdev_read(fs->bdev, lba, fs->sectors_per_block, buf);
}

static int ext2_write_block(ext2_fs_t *fs, uint32_t block_num, const void *buf) {
    if (!block_num) return -1;
    uint64_t lba = (uint64_t)block_num * fs->sectors_per_block;
    return bdev_write(fs->bdev, lba, fs->sectors_per_block, buf);
}

static int ext2_flush_bitmap_cache(ext2_fs_t *fs) {
    if (!fs->bitmap_dirty || fs->cached_bitmap_blk == 0) {
        return 0;
    }
    if (ext2_write_block(fs, fs->cached_bitmap_blk, fs->bitmap_buf) != 0) {
        return -1;
    }
    fs->bitmap_dirty = false;
    return 0;
}

static int ext2_load_bitmap_block(ext2_fs_t *fs, uint32_t bitmap_blk) {
    if (fs->cached_bitmap_blk == bitmap_blk) {
        return 0;
    }
    if (ext2_flush_bitmap_cache(fs) != 0) {
        return -1;
    }
    if (ext2_read_block(fs, bitmap_blk, fs->bitmap_buf) != 0) {
        fs->cached_bitmap_blk = 0;
        return -1;
    }
    fs->cached_bitmap_blk = bitmap_blk;
    return 0;
}

static int ext2_flush_ind_cache(ext2_fs_t *fs) {
    if (!fs->ind_dirty || fs->cached_ind_blk == 0) {
        return 0;
    }
    if (ext2_write_block(fs, fs->cached_ind_blk, fs->ind_buf) != 0) {
        return -1;
    }
    fs->ind_dirty = false;
    return 0;
}

static int ext2_load_ind_block(ext2_fs_t *fs, uint32_t ind_blk) {
    if (fs->cached_ind_blk == ind_blk) {
        return 0;
    }
    if (ext2_flush_ind_cache(fs) != 0) {
        return -1;
    }
    if (ext2_read_block(fs, ind_blk, fs->ind_buf) != 0) {
        fs->cached_ind_blk = 0;
        return -1;
    }
    fs->cached_ind_blk = ind_blk;
    return 0;
}

static int ext2_load_dind_block(ext2_fs_t *fs, uint32_t dind_blk) {
    if (fs->cached_dind_blk == dind_blk) {
        return 0;
    }
    if (ext2_read_block(fs, dind_blk, fs->dind_buf) != 0) {
        fs->cached_dind_blk = 0;
        return -1;
    }
    fs->cached_dind_blk = dind_blk;
    return 0;
}

static int ext2_sync_bgdt(ext2_fs_t *fs) {
    if (!fs->bgdt_dirty) return 0;

    uint32_t bgdt_block = (fs->block_size == 1024) ? 2 : 1;
    size_t bgdt_bytes = fs->block_groups_count * sizeof(ext2_group_desc_t);
    size_t bgdt_blocks = (bgdt_bytes + fs->block_size - 1) / fs->block_size;

    for (size_t i = 0; i < bgdt_blocks; i++) {
        if (ext2_write_block(fs, bgdt_block + (uint32_t)i, ((const uint8_t *)fs->bgdt) + (i * fs->block_size)) != 0) {
            return -1;
        }
    }
    fs->bgdt_dirty = false;
    return 0;
}

static void ext2_flush_metadata(ext2_fs_t *fs) {
    ext2_flush_ind_cache(fs);
    ext2_flush_bitmap_cache(fs);
    ext2_sync_bgdt(fs);
}

/* --- File Block Lookup --- */

static uint32_t ext2_get_file_block(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t logical_block) {
    if (logical_block < 12) {
        return inode->i_block[logical_block];
    }

    uint32_t pointers_per_block = fs->block_size / sizeof(uint32_t);
    logical_block -= 12;

    /* Singly Indirect Block */
    if (logical_block < pointers_per_block) {
        if (!inode->i_block[12]) return 0;
        if (ext2_load_ind_block(fs, inode->i_block[12]) != 0) return 0;
        return fs->ind_buf[logical_block];
    }

    logical_block -= pointers_per_block;

    /* Doubly Indirect Block */
    uint64_t dbl_pointers = (uint64_t)pointers_per_block * pointers_per_block;
    if (logical_block < dbl_pointers) {
        if (!inode->i_block[13]) return 0;
        if (ext2_load_dind_block(fs, inode->i_block[13]) != 0) return 0;

        uint32_t first_idx  = logical_block / pointers_per_block;
        uint32_t second_idx = logical_block % pointers_per_block;
        uint32_t second_table_blk = fs->dind_buf[first_idx];
        if (!second_table_blk) return 0;

        if (ext2_load_ind_block(fs, second_table_blk) != 0) return 0;
        return fs->ind_buf[second_idx];
    }

    return 0;
}

/* --- Inode I/O --- */

static int ext2_read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out) {
    if (ino == 0 || ino > fs->sb.s_inodes_count) return -1;

    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;

    uint32_t table_block = fs->bgdt[group].bg_inode_table;
    uint32_t block_offset = (index * fs->inode_size) / fs->block_size;
    uint32_t byte_offset  = (index * fs->inode_size) % fs->block_size;

    uint8_t *buf = (uint8_t *)kmalloc(fs->block_size);
    if (!buf) return -1;

    if (ext2_read_block(fs, table_block + block_offset, buf) != 0) {
        kfree(buf);
        return -1;
    }

    memcpy(out, buf + byte_offset, sizeof(ext2_inode_t));
    kfree(buf);
    return 0;
}

static int ext2_write_inode(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in) {
    if (ino == 0 || ino > fs->sb.s_inodes_count) return -1;

    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;

    uint32_t table_block = fs->bgdt[group].bg_inode_table;
    uint32_t block_offset = (index * fs->inode_size) / fs->block_size;
    uint32_t byte_offset  = (index * fs->inode_size) % fs->block_size;

    uint8_t *buf = (uint8_t *)kmalloc(fs->block_size);
    if (!buf) return -1;

    if (ext2_read_block(fs, table_block + block_offset, buf) != 0) {
        kfree(buf);
        return -1;
    }

    memcpy(buf + byte_offset, in, sizeof(ext2_inode_t));

    int res = ext2_write_block(fs, table_block + block_offset, buf);
    kfree(buf);
    return res;
}

/* --- Symlink & Node Creation --- */

static int64_t ext2_readlink(vfs_node_t *node, char *buf, size_t size) {
    if (!node || !node->priv || !buf || size == 0 || !(node->flags & VFS_SYMLINK)) {
        return -1;
    }

    ext2_node_priv_t *priv = (ext2_node_priv_t *)node->priv;
    ext2_fs_t *fs = priv->fs;
    size_t link_len = priv->inode.i_size;
    if (link_len >= size) {
        link_len = size - 1;
    }

    if (priv->inode.i_size < 60 && priv->inode.i_blocks == 0) {
        memcpy(buf, (const char *)priv->inode.i_block, link_len);
        buf[link_len] = '\0';
        return (int64_t)link_len;
    }

    uint8_t *block_buf = (uint8_t *)kmalloc(fs->block_size);
    if (!block_buf) return -1;

    uint64_t flags = spinlock_irqsave(&fs->lock);
    uint32_t phys = ext2_get_file_block(fs, &priv->inode, 0);
    if (!phys || ext2_read_block(fs, phys, block_buf) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        kfree(block_buf);
        return -1;
    }
    spinlock_irqrestore(&fs->lock, flags);

    if (link_len > fs->block_size) link_len = fs->block_size;
    memcpy(buf, block_buf, link_len);
    buf[link_len] = '\0';
    kfree(block_buf);
    return (int64_t)link_len;
}

static const vfs_ops_t s_ext2_symlink_ops = {
    .readlink = ext2_readlink,
};

static vfs_node_t *ext2_create_vfs_node(ext2_fs_t *fs, uint32_t ino, const char *name) {
    ext2_inode_t inode;
    if (ext2_read_inode(fs, ino, &inode) != 0) return NULL;

    if (strcmp(name, "sleep") == 0 || strcmp(name, "busybox") == 0) {
    klog_printf("[EXT2] name='%s' ino=%u mode=0x%x size=%u (0x%x) blocks=%u\n",
                name, ino, inode.i_mode, inode.i_size, inode.i_size, inode.i_blocks);
    }

    vfs_node_t *node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    ext2_node_priv_t *priv = (ext2_node_priv_t *)kmalloc(sizeof(ext2_node_priv_t));
    if (!node || !priv) {
        if (node) kfree(node);
        if (priv) kfree(priv);
        return NULL;
    }

    memset(node, 0, sizeof(vfs_node_t));
    strncpy(node->name, name, sizeof(node->name) - 1);
    node->inode = ino;
    node->size  = inode.i_size;

    priv->fs    = fs;
    priv->ino   = ino;
    priv->inode = inode;
    node->priv  = priv;

    uint16_t fmt = inode.i_mode & 0xF000;
    if (fmt == 0x4000) {
        node->flags = VFS_DIRECTORY;
        node->ops   = (vfs_ops_t *)&s_ext2_dir_ops;
    } else if (fmt == 0xA000) {
        node->flags = VFS_SYMLINK;
        node->ops   = (vfs_ops_t *)&s_ext2_symlink_ops;
    } else {
        node->flags = VFS_FILE;
        node->ops   = (vfs_ops_t *)&s_ext2_file_ops;
    }

    return node;
}

/* --- VFS Read & Directory Lookup --- */

static int64_t ext2_node_read(vfs_file_t *file, void *buf, size_t count) {
    if (!file || !file->node || !file->node->priv || !buf || count == 0) return 0;

    ext2_node_priv_t *priv = (ext2_node_priv_t *)file->node->priv;
    ext2_fs_t *fs = priv->fs;
    uint32_t file_size = priv->inode.i_size;

    if (file->offset >= file_size) return 0;
    if (file->offset + count > file_size) {
        count = file_size - file->offset;
    }

    uint8_t *block_buf = NULL;
    uint8_t *dst = (uint8_t *)buf;
    size_t bytes_read = 0;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    while (bytes_read < count) {
        uint32_t logical_block = (uint32_t)(file->offset / fs->block_size);
        uint32_t offset_in_block = (uint32_t)(file->offset % fs->block_size);
        size_t remaining = count - bytes_read;

        /* Fast path: block-aligned multi-block contiguous read */
        if (offset_in_block == 0 && remaining >= fs->block_size) {
            uint32_t first_phys = ext2_get_file_block(fs, &priv->inode, logical_block);
            if (first_phys != 0) {
                uint32_t max_blocks = (uint32_t)(remaining / fs->block_size);
                uint32_t run_blocks = 1;
                uint32_t tail_phys = first_phys;

                while (run_blocks < max_blocks) {
                    uint32_t next_phys = ext2_get_file_block(fs, &priv->inode, logical_block + run_blocks);
                    if (next_phys != tail_phys + 1) break;
                    tail_phys = next_phys;
                    run_blocks++;
                }

                size_t run_bytes = (size_t)run_blocks * fs->block_size;
                uint64_t lba = (uint64_t)first_phys * fs->sectors_per_block;
                if (bdev_read(fs->bdev, lba, run_blocks * fs->sectors_per_block, dst + bytes_read) != 0) {
                    if (block_buf) kfree(block_buf);
                    spinlock_irqrestore(&fs->lock, flags);
                    return bytes_read > 0 ? (int64_t)bytes_read : -EIO;
                }

                bytes_read   += run_bytes;
                file->offset += run_bytes;
                continue;
            }
        }

        if (!block_buf) {
            block_buf = (uint8_t *)kmalloc(fs->block_size);
            if (!block_buf) {
                spinlock_irqrestore(&fs->lock, flags);
                return bytes_read > 0 ? (int64_t)bytes_read : -ENOMEM;
            } 
        }

        size_t to_copy = fs->block_size - offset_in_block;
        if (to_copy > remaining) to_copy = remaining;

        uint32_t phys = ext2_get_file_block(fs, &priv->inode, logical_block);
        if (phys == 0) {
            memset(block_buf, 0, fs->block_size);
        } else {
            ext2_read_block(fs, phys, block_buf);
        }

        memcpy(dst + bytes_read, block_buf + offset_in_block, to_copy);
        bytes_read   += to_copy;
        file->offset += to_copy;
    }

    if (block_buf) kfree(block_buf);
    spinlock_irqrestore(&fs->lock, flags);
    return (int64_t)bytes_read;
}

static vfs_node_t *ext2_node_lookup_unlocked(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return NULL;
    ext2_node_priv_t *priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = priv->fs;

    uint8_t *block_buf = (uint8_t *)kmalloc(fs->block_size);
    if (!block_buf) return NULL;

    size_t file_size = priv->inode.i_size;
    uint32_t num_blocks = (uint32_t)((file_size + fs->block_size - 1) / fs->block_size);

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys = ext2_get_file_block(fs, &priv->inode, b);
        if (!phys) continue;
        ext2_read_block(fs, phys, block_buf);

        uint32_t offset = 0;
        while (offset < fs->block_size && offset < file_size - (b * fs->block_size)) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(block_buf + offset);
            if (!entry->rec_len) break;

            if (entry->inode != 0 && entry->name_len == strlen(name)) {
                if (strncmp(entry->name, name, entry->name_len) == 0) {
                    uint32_t found_ino = entry->inode;
                    kfree(block_buf);
                    vfs_node_t *target = ext2_create_vfs_node(fs, found_ino, name);
                    if (target) target->parent = parent;
                    return target;
                }
            }
            offset += entry->rec_len;
        }
    }

    kfree(block_buf);
    return NULL;
}

static vfs_node_t *ext2_node_lookup(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return NULL;
    ext2_fs_t *fs = ((ext2_node_priv_t *)parent->priv)->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);
    vfs_node_t *res = ext2_node_lookup_unlocked(parent, name);
    spinlock_irqrestore(&fs->lock, flags);
    return res;
}

static int ext2_node_readdir(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out) {
    if (!dir || !dir->priv || !out) return -1;
    ext2_node_priv_t *priv = (ext2_node_priv_t *)dir->priv;
    ext2_fs_t *fs = priv->fs;

    uint8_t *block_buf = (uint8_t *)kmalloc(fs->block_size);
    if (!block_buf) return -1;

    size_t file_size = priv->inode.i_size;
    uint32_t num_blocks = (uint32_t)((file_size + fs->block_size - 1) / fs->block_size);
    uint64_t current_idx = 0;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys = ext2_get_file_block(fs, &priv->inode, b);
        if (!phys) continue;
        ext2_read_block(fs, phys, block_buf);

        uint32_t offset = 0;
        while (offset < fs->block_size && offset < file_size - (b * fs->block_size)) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(block_buf + offset);
            if (!entry->rec_len) break;

            if (entry->inode != 0) {
                if (current_idx == index) {
                    size_t len = entry->name_len;
                    if (len >= sizeof(out->name)) len = sizeof(out->name) - 1;
                    memcpy(out->name, entry->name, len);
                    out->name[len] = '\0';
                    out->inode = entry->inode;
                    if (entry->file_type == EXT2_FT_DIR) {
                        out->type = VFS_DIRECTORY;
                    } else if (entry->file_type == EXT2_FT_SYMLINK) {
                        out->type = VFS_SYMLINK;
                    } else {
                        out->type = VFS_FILE;
                    }
                    kfree(block_buf);
                    spinlock_irqrestore(&fs->lock, flags);
                    return 0;
                }
                current_idx++;
            }
            offset += entry->rec_len;
        }
    }

    kfree(block_buf);
    spinlock_irqrestore(&fs->lock, flags);
    return -1;
}

/* --- Mount --- */

vfs_node_t *ext2_mount(block_device_t *bdev) {
    if (!bdev) return NULL;

    uint8_t sb_buf[1024];
    if (bdev_read(bdev, 2, 2, sb_buf) != 0) {
        return NULL;
    }

    ext2_superblock_t *sb = (ext2_superblock_t *)sb_buf;
    if (sb->s_magic != EXT2_SUPER_MAGIC) {
        klog_printf("[EXT2] Bad magic: 0x%04X (expected 0xEF53)\n", sb->s_magic);
        return NULL;
    }

    ext2_fs_t *fs = (ext2_fs_t *)kmalloc(sizeof(ext2_fs_t));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(ext2_fs_t));

    fs->bdev               = bdev;
    memcpy(&fs->sb, sb, sizeof(ext2_superblock_t));
    fs->block_size         = 1024 << sb->s_log_block_size;
    fs->sectors_per_block  = fs->block_size / bdev->block_size;
    fs->inode_size         = (sb->s_rev_level >= 1) ? sb->s_inode_size : 128;
    fs->block_groups_count = (sb->s_blocks_count + sb->s_blocks_per_group - 1) / sb->s_blocks_per_group;
    fs->lock               = SPINLOCK_INIT;

    uint32_t bgdt_block = (fs->block_size == 1024) ? 2 : 1;
    size_t bgdt_bytes = fs->block_groups_count * sizeof(ext2_group_desc_t);
    size_t bgdt_blocks = (bgdt_bytes + fs->block_size - 1) / fs->block_size;

    fs->bgdt       = (ext2_group_desc_t *)kmalloc(bgdt_blocks * fs->block_size);
    fs->bitmap_buf = (uint8_t *)kmalloc(fs->block_size);
    fs->ind_buf    = (uint32_t *)kmalloc(fs->block_size);
    fs->dind_buf   = (uint32_t *)kmalloc(fs->block_size);
    if (!fs->bgdt || !fs->bitmap_buf || !fs->ind_buf || !fs->dind_buf) {
        if (fs->bgdt) kfree(fs->bgdt);
        if (fs->bitmap_buf) kfree(fs->bitmap_buf);
        if (fs->ind_buf) kfree(fs->ind_buf);
        if (fs->dind_buf) kfree(fs->dind_buf);
        kfree(fs);
        return NULL;
    }

    for (size_t i = 0; i < bgdt_blocks; i++) {
        ext2_read_block(fs, bgdt_block + (uint32_t)i, ((uint8_t *)fs->bgdt) + (i * fs->block_size));
    }

    klog_printf("[EXT2] Mounted volume '%s', block_size=%u, inodes=%u\n",
                fs->sb.s_volume_name[0] ? fs->sb.s_volume_name : "unnamed",
                fs->block_size, fs->sb.s_inodes_count);

    vfs_node_t *root_node = ext2_create_vfs_node(fs, EXT2_ROOT_INO, "/");
    if (root_node) {
        root_node->parent = root_node;
    }
    return root_node;
}

/* --- Cached Block & Inode Allocation --- */

static uint32_t ext2_alloc_block(ext2_fs_t *fs, bool zero_block) {
    for (uint32_t pass = 0; pass < fs->block_groups_count; pass++) {
        uint32_t g = (fs->last_alloc_group + pass) % fs->block_groups_count;
        if (fs->bgdt[g].bg_free_blocks_count == 0) continue;

        uint32_t bitmap_block = fs->bgdt[g].bg_block_bitmap;
        if (ext2_load_bitmap_block(fs, bitmap_block) != 0) continue;

        uint32_t max_blocks_in_group = fs->sb.s_blocks_per_group;
        uint32_t group_start_blk = (g * fs->sb.s_blocks_per_group) + fs->sb.s_first_data_block;
        if (group_start_blk + max_blocks_in_group > fs->sb.s_blocks_count) {
            max_blocks_in_group = fs->sb.s_blocks_count - group_start_blk;
        }

        for (uint32_t b = 0; b < max_blocks_in_group; b++) {
            uint32_t byte_idx = b / 8;
            uint8_t bit_mask = (uint8_t)(1U << (b % 8));

            if (!(fs->bitmap_buf[byte_idx] & bit_mask)) {
                fs->bitmap_buf[byte_idx] |= bit_mask;
                fs->bitmap_dirty = true;
                fs->last_alloc_group = g;

                uint32_t block_num = group_start_blk + b;

                if (zero_block) {
                    uint8_t *zero_buf = (uint8_t *)kmalloc(fs->block_size);
                    if (zero_buf) {
                        memset(zero_buf, 0, fs->block_size);
                        ext2_write_block(fs, block_num, zero_buf);
                        kfree(zero_buf);
                    }
                }

                fs->bgdt[g].bg_free_blocks_count--;
                fs->sb.s_free_blocks_count--;
                fs->bgdt_dirty = true;
                return block_num;
            }
        }
    }

    return 0; /* Disk full */
}

static uint32_t ext2_alloc_inode(ext2_fs_t *fs, int is_dir) {
    uint8_t *bitmap = (uint8_t *)kmalloc(fs->block_size);
    if (!bitmap) return 0;

    for (uint32_t g = 0; g < fs->block_groups_count; g++) {
        if (fs->bgdt[g].bg_free_inodes_count == 0) continue;

        uint32_t bitmap_block = fs->bgdt[g].bg_inode_bitmap;
        if (ext2_read_block(fs, bitmap_block, bitmap) != 0) continue;

        for (uint32_t i = 0; i < fs->sb.s_inodes_per_group; i++) {
            uint32_t byte_idx = i / 8;
            uint8_t bit_mask = (uint8_t)(1U << (i % 8));

            if (!(bitmap[byte_idx] & bit_mask)) {
                bitmap[byte_idx] |= bit_mask;
                ext2_write_block(fs, bitmap_block, bitmap);

                fs->bgdt[g].bg_free_inodes_count--;
                if (is_dir) {
                    fs->bgdt[g].bg_used_dirs_count++;
                }
                fs->sb.s_free_inodes_count--;
                fs->bgdt_dirty = true;
                ext2_sync_bgdt(fs);

                kfree(bitmap);
                return (g * fs->sb.s_inodes_per_group) + i + 1;
            }
        }
    }

    kfree(bitmap);
    return 0;
}

static uint32_t ext2_get_or_alloc_file_block(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t logical_block, bool zero_data) {
    /* 1. Direct blocks (0..11) */
    if (logical_block < 12) {
        if (inode->i_block[logical_block] == 0) {
            uint32_t blk = ext2_alloc_block(fs, zero_data);
            if (!blk) return 0;
            inode->i_block[logical_block] = blk;
            inode->i_blocks += (fs->block_size / 512);
        }
        return inode->i_block[logical_block];
    }

    uint32_t pointers_per_block = fs->block_size / sizeof(uint32_t);
    logical_block -= 12;

    /* 2. Singly Indirect Block (i_block[12]) */
    if (logical_block < pointers_per_block) {
        if (inode->i_block[12] == 0) {
            uint32_t indirect_table = ext2_alloc_block(fs, true);
            if (!indirect_table) return 0;
            inode->i_block[12] = indirect_table;
            inode->i_blocks += (fs->block_size / 512);
        }

        if (ext2_load_ind_block(fs, inode->i_block[12]) != 0) return 0;

        if (fs->ind_buf[logical_block] == 0) {
            uint32_t blk = ext2_alloc_block(fs, zero_data);
            if (!blk) return 0;
            fs->ind_buf[logical_block] = blk;
            fs->ind_dirty = true;
            inode->i_blocks += (fs->block_size / 512);
        }

        return fs->ind_buf[logical_block];
    }

    logical_block -= pointers_per_block;

    /* 3. Doubly Indirect Block (i_block[13]) */
    uint64_t dbl_pointers = (uint64_t)pointers_per_block * pointers_per_block;
    if (logical_block < dbl_pointers) {
        if (inode->i_block[13] == 0) {
            uint32_t d_indirect_table = ext2_alloc_block(fs, true);
            if (!d_indirect_table) return 0;
            inode->i_block[13] = d_indirect_table;
            inode->i_blocks += (fs->block_size / 512);
        }

        if (ext2_load_dind_block(fs, inode->i_block[13]) != 0) return 0;

        uint32_t first_idx  = logical_block / pointers_per_block;
        uint32_t second_idx = logical_block % pointers_per_block;

        if (fs->dind_buf[first_idx] == 0) {
            uint32_t leaf_table = ext2_alloc_block(fs, true);
            if (!leaf_table) return 0;
            fs->dind_buf[first_idx] = leaf_table;
            inode->i_blocks += (fs->block_size / 512);
            ext2_write_block(fs, inode->i_block[13], fs->dind_buf);
        }

        uint32_t second_table_blk = fs->dind_buf[first_idx];
        if (ext2_load_ind_block(fs, second_table_blk) != 0) return 0;

        if (fs->ind_buf[second_idx] == 0) {
            uint32_t blk = ext2_alloc_block(fs, zero_data);
            if (!blk) return 0;
            fs->ind_buf[second_idx] = blk;
            fs->ind_dirty = true;
            inode->i_blocks += (fs->block_size / 512);
        }

        return fs->ind_buf[second_idx];
    }

    return 0; /* Exceeds doubly indirect limit */
}

/* --- Contiguous Batched File Write --- */

static int64_t ext2_node_write(vfs_file_t *file, const void *buf, size_t count) {
    if (!file || !file->node || !file->node->priv || !buf || count == 0) return 0;

    ext2_node_priv_t *priv = (ext2_node_priv_t *)file->node->priv;
    ext2_fs_t *fs = priv->fs;
    const uint8_t *src = (const uint8_t *)buf;

    uint8_t *block_buf = NULL;
    size_t bytes_written = 0;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    while (bytes_written < count) {
        uint32_t logical_block   = (uint32_t)(file->offset / fs->block_size);
        uint32_t offset_in_block = (uint32_t)(file->offset % fs->block_size);
        size_t remaining = count - bytes_written;

        /* Fast path: block-aligned multi-block contiguous write */
        if (offset_in_block == 0 && remaining >= fs->block_size) {
            uint32_t first_phys = ext2_get_or_alloc_file_block(fs, &priv->inode, logical_block, true);
            if (first_phys == 0) {
                if (block_buf) kfree(block_buf);
                ext2_flush_metadata(fs);
                ext2_write_inode(fs, priv->ino, &priv->inode);
                spinlock_irqrestore(&fs->lock, flags);
                return bytes_written > 0 ? (int64_t)bytes_written : -ENOSPC;
            }

            /* Cap run to a small contiguous kernel bounce buffer (e.g., 32 KB = 8 blocks) */
            uint32_t max_blocks = (uint32_t)(remaining / fs->block_size);
            if (max_blocks > 8) max_blocks = 8;

            uint32_t run_blocks = 1;
            uint32_t tail_phys = first_phys;

            while (run_blocks < max_blocks) {
                uint32_t next_phys = ext2_get_or_alloc_file_block(fs, &priv->inode, logical_block + run_blocks, true);
                if (next_phys == 0 || next_phys != tail_phys + 1) {
                    break;
                }
                tail_phys = next_phys;
                run_blocks++;
            }

            size_t run_bytes = (size_t)run_blocks * fs->block_size;
            void *bounce = kmalloc(run_bytes);
            if (!bounce) {
                if (block_buf) kfree(block_buf);
                ext2_flush_metadata(fs);
                ext2_write_inode(fs, priv->ino, &priv->inode);
                spinlock_irqrestore(&fs->lock, flags);
                return bytes_written > 0 ? (int64_t)bytes_written : -ENOMEM;
            }

            memcpy(bounce, src + bytes_written, run_bytes);
            uint64_t lba = (uint64_t)first_phys * fs->sectors_per_block;

            int err = bdev_write(fs->bdev, lba, run_blocks * fs->sectors_per_block, bounce);
            kfree(bounce);

            if (err != 0) {
                if (block_buf) kfree(block_buf);
                ext2_flush_metadata(fs);
                ext2_write_inode(fs, priv->ino, &priv->inode);
                spinlock_irqrestore(&fs->lock, flags);
                return bytes_written > 0 ? (int64_t)bytes_written : -EIO;
            }

            bytes_written += run_bytes;
            file->offset  += run_bytes;

            if (file->offset > priv->inode.i_size) {
                priv->inode.i_size = (uint32_t)file->offset;
                file->node->size = priv->inode.i_size;
            }
            continue;
        }

        /* Slow path: partial head or tail block */
        if (!block_buf) {
            block_buf = (uint8_t *)kmalloc(fs->block_size);
            if (!block_buf) {
                ext2_flush_metadata(fs);
                spinlock_irqrestore(&fs->lock, flags);
                return bytes_written > 0 ? (int64_t)bytes_written : -ENOMEM;
            }
        }

        size_t to_copy = fs->block_size - offset_in_block;
        if (to_copy > remaining) {
            to_copy = remaining;
        }

        uint32_t phys = ext2_get_or_alloc_file_block(fs, &priv->inode, logical_block, true);
        if (phys == 0) {
            kfree(block_buf);
            ext2_flush_metadata(fs);
            ext2_write_inode(fs, priv->ino, &priv->inode);
            spinlock_irqrestore(&fs->lock, flags);
            return bytes_written > 0 ? (int64_t)bytes_written : -ENOSPC;
        }

        uint64_t blcok_start = (uint64_t)logical_block * fs->block_size;
        if (blcok_start < priv->inode.i_size) {
            ext2_read_block(fs, phys, block_buf);
        } else {
            memset(block_buf, 0, fs->block_size);
        }

        memcpy(block_buf + offset_in_block, src + bytes_written, to_copy);
        if (ext2_write_block(fs, phys, block_buf) != 0) {
            kfree(block_buf);
            ext2_flush_metadata(fs);
            ext2_write_inode(fs, priv->ino, &priv->inode);
            spinlock_irqrestore(&fs->lock, flags);
            return bytes_written > 0 ? (int64_t)bytes_written : -EIO;
        }

        bytes_written += to_copy;
        file->offset  += to_copy;

        if (file->offset > priv->inode.i_size) {
            priv->inode.i_size = (uint32_t)file->offset;
            file->node->size = priv->inode.i_size;
        }
    }

    if (block_buf) kfree(block_buf);
    ext2_flush_metadata(fs);
    ext2_write_inode(fs, priv->ino, &priv->inode);
    spinlock_irqrestore(&fs->lock, flags);
    return (int64_t)bytes_written;
}

static const vfs_ops_t s_ext2_file_ops = {
    .read  = ext2_node_read,
    .write = ext2_node_write
};

/* --- Directory Entry & File Lifecycle Helpers --- */

#define EXT2_DIR_REC_LEN(name_len) (((sizeof(ext2_dir_entry_t) + (name_len) + 3) & ~3))

static int ext2_add_dir_entry(ext2_fs_t *fs, ext2_inode_t *dir_inode, uint32_t dir_ino,
                              uint32_t new_ino, const char *name, uint8_t file_type) {
    size_t name_len = strlen(name);
    uint16_t needed_len = EXT2_DIR_REC_LEN(name_len);

    uint8_t *buf = (uint8_t *)kmalloc(fs->block_size);
    if (!buf) return -1;

    size_t num_blocks = (dir_inode->i_size + fs->block_size - 1) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys = ext2_get_file_block(fs, dir_inode, b);
        if (!phys) continue;

        ext2_read_block(fs, phys, buf);
        uint32_t offset = 0;

        while (offset < fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf + offset);
            uint16_t actual_used = EXT2_DIR_REC_LEN(entry->name_len);

            if (entry->rec_len >= actual_used + needed_len) {
                uint16_t old_rec_len = entry->rec_len;
                entry->rec_len = actual_used;

                ext2_dir_entry_t *new_entry = (ext2_dir_entry_t *)(buf + offset + actual_used);
                new_entry->inode = new_ino;
                new_entry->rec_len = old_rec_len - actual_used;
                new_entry->name_len = (uint8_t)name_len;
                new_entry->file_type = file_type;
                memcpy(new_entry->name, name, name_len);

                ext2_write_block(fs, phys, buf);
                kfree(buf);
                return 0;
            }

            offset += entry->rec_len;
        }
    }

    uint32_t new_block = ext2_alloc_block(fs, true);
    ext2_flush_metadata(fs);
    if (!new_block) {
        kfree(buf);
        return -1;
    }

    memset(buf, 0, fs->block_size);
    ext2_dir_entry_t *new_entry = (ext2_dir_entry_t *)buf;
    new_entry->inode = new_ino;
    new_entry->rec_len = (uint16_t)fs->block_size;
    new_entry->name_len = (uint8_t)name_len;
    new_entry->file_type = file_type;
    memcpy(new_entry->name, name, name_len);

    uint32_t logical_block = dir_inode->i_size / fs->block_size;
    if (logical_block < 12) {
        dir_inode->i_block[logical_block] = new_block;
        dir_inode->i_blocks += (fs->block_size / 512);
    }
    dir_inode->i_size += fs->block_size;

    ext2_write_block(fs, new_block, buf);
    ext2_write_inode(fs, dir_ino, dir_inode);

    kfree(buf);
    return 0;
}

static int ext2_node_symlink(vfs_node_t *parent, const char *name, const char *target) {
    if (!parent || !parent->priv || !name || !target) return -1;

    ext2_node_priv_t *parent_priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = parent_priv->fs;

    size_t target_len = strlen(target);
    if (target_len == 0 || target_len >= fs->block_size) {
        return -1;
    }

    uint64_t flags = spinlock_irqsave(&fs->lock);

    uint32_t ino = ext2_alloc_inode(fs, 0);
    if (!ino) {
        spinlock_irqrestore(&fs->lock, flags);
        return -1;
    }

    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(ext2_inode_t));
    new_inode.i_mode        = 0xA1FF;
    new_inode.i_links_count = 1;
    new_inode.i_size        = (uint32_t)target_len;

    if (target_len < 60) {
        memcpy((char *)new_inode.i_block, target, target_len);
        new_inode.i_blocks = 0;
    } else {
        uint32_t blk = ext2_alloc_block(fs, true);
        ext2_flush_metadata(fs);
        if (!blk) {
            spinlock_irqrestore(&fs->lock, flags);
            return -1;
        }

        uint8_t *blk_buf = (uint8_t *)kmalloc(fs->block_size);
        if (!blk_buf) {
            spinlock_irqrestore(&fs->lock, flags);
            return -1;
        }

        memset(blk_buf, 0, fs->block_size);
        memcpy(blk_buf, target, target_len);
        ext2_write_block(fs, blk, blk_buf);
        kfree(blk_buf);

        new_inode.i_block[0] = blk;
        new_inode.i_blocks   = fs->block_size / 512;
    }

    if (ext2_write_inode(fs, ino, &new_inode) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -1;
    }

    if (ext2_add_dir_entry(fs, &parent_priv->inode, parent_priv->ino, ino, name, EXT2_FT_SYMLINK) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -1;
    }

    ext2_write_inode(fs, parent_priv->ino, &parent_priv->inode);
    spinlock_irqrestore(&fs->lock, flags);
    return 0;
}

static vfs_node_t *ext2_node_create(vfs_node_t *parent, const char *name, uint32_t mode) {
    (void)mode;
    if (!parent || !parent->priv || !name) return NULL;
    ext2_node_priv_t *parent_priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = parent_priv->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    uint32_t ino = ext2_alloc_inode(fs, 0);
    if (!ino) {
        spinlock_irqrestore(&fs->lock, flags);
        return NULL;
    }

    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(ext2_inode_t));
    new_inode.i_mode = 0x81A4; /* S_IFREG | 0644 */
    new_inode.i_links_count = 1;
    new_inode.i_size = 0;

    ext2_write_inode(fs, ino, &new_inode);

    if (ext2_add_dir_entry(fs, &parent_priv->inode, parent_priv->ino, ino, name, EXT2_FT_REG_FILE) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return NULL;
    }

    vfs_node_t *node = ext2_create_vfs_node(fs, ino, name);
    if (node) {
        node->parent = parent;
    }
    spinlock_irqrestore(&fs->lock, flags);
    return node;
}

/* Free a single block back to its block group bitmap (cached) */
static void ext2_free_block(ext2_fs_t *fs, uint32_t block_num) {
    if (block_num < fs->sb.s_first_data_block || block_num >= fs->sb.s_blocks_count) return;

    uint32_t rel = block_num - fs->sb.s_first_data_block;
    uint32_t g   = rel / fs->sb.s_blocks_per_group;
    uint32_t b   = rel % fs->sb.s_blocks_per_group;

    uint32_t bitmap_block = fs->bgdt[g].bg_block_bitmap;
    if (ext2_load_bitmap_block(fs, bitmap_block) == 0) {
        uint32_t byte_idx = b / 8;
        uint8_t  bit_mask = (uint8_t)(1U << (b % 8));
        if (fs->bitmap_buf[byte_idx] & bit_mask) {
            fs->bitmap_buf[byte_idx] &= ~bit_mask;
            fs->bitmap_dirty = true;
            fs->bgdt[g].bg_free_blocks_count++;
            fs->sb.s_free_blocks_count++;
            fs->bgdt_dirty = true;
            if (g < fs->last_alloc_group) {
                fs->last_alloc_group = g;
            }
        }
    }
}

/* Free all direct, singly indirect, and doubly indirect blocks of an inode */
static void ext2_free_inode_data_blocks(ext2_fs_t *fs, ext2_inode_t *inode) {
    uint32_t ptrs = fs->block_size / sizeof(uint32_t);

    /* 1. Direct blocks (0..11) */
    for (int i = 0; i < 12; i++) {
        if (inode->i_block[i]) {
            ext2_free_block(fs, inode->i_block[i]);
            inode->i_block[i] = 0;
        }
    }

    /* 2. Singly indirect block (i_block[12]) */
    if (inode->i_block[12]) {
        if (fs->cached_ind_blk == inode->i_block[12]) {
            fs->cached_ind_blk = 0;
            fs->ind_dirty = false;
        }
        uint32_t *ind = (uint32_t *)kmalloc(fs->block_size);
        if (ind) {
            if (ext2_read_block(fs, inode->i_block[12], ind) == 0) {
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (ind[i]) {
                        ext2_free_block(fs, ind[i]);
                    }
                }
            }
            kfree(ind);
        }
        ext2_free_block(fs, inode->i_block[12]);
        inode->i_block[12] = 0;
    }

    /* 3. Doubly indirect block (i_block[13]) */
    if (inode->i_block[13]) {
        if (fs->cached_dind_blk == inode->i_block[13]) {
            fs->cached_dind_blk = 0;
        }
        uint32_t *d_ind = (uint32_t *)kmalloc(fs->block_size);
        uint32_t *leaf  = (uint32_t *)kmalloc(fs->block_size);
        if (d_ind && leaf) {
            if (ext2_read_block(fs, inode->i_block[13], d_ind) == 0) {
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (!d_ind[i]) continue;
                    if (fs->cached_ind_blk == d_ind[i]) {
                        fs->cached_ind_blk = 0;
                        fs->ind_dirty = false;
                    }
                    if (ext2_read_block(fs, d_ind[i], leaf) == 0) {
                        for (uint32_t j = 0; j < ptrs; j++) {
                            if (leaf[j]) {
                                ext2_free_block(fs, leaf[j]);
                            }
                        }
                    }
                    ext2_free_block(fs, d_ind[i]);
                }
            }
        }
        if (leaf)  kfree(leaf);
        if (d_ind) kfree(d_ind);
        ext2_free_block(fs, inode->i_block[13]);
        inode->i_block[13] = 0;
    }

    inode->i_blocks = 0;
    ext2_flush_metadata(fs);
}

static void ext2_free_inode_and_blocks(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode, bool is_dir) {
    bool is_fast_symlink = (((inode->i_mode & 0xF000) == 0xA000) && inode->i_size < 60 && inode->i_blocks == 0);

    if (!is_fast_symlink) {
        ext2_free_inode_data_blocks(fs, inode);
    }

    memset(inode, 0, sizeof(ext2_inode_t));
    ext2_write_inode(fs, ino, inode);

    uint32_t g = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t idx = (ino - 1) % fs->sb.s_inodes_per_group;

    uint8_t *bitmap = (uint8_t *)kmalloc(fs->block_size);
    if (!bitmap) return;

    uint32_t bitmap_block = fs->bgdt[g].bg_inode_bitmap;
    if (ext2_read_block(fs, bitmap_block, bitmap) == 0) {
        uint32_t byte_idx = idx / 8;
        uint8_t  bit_mask = (uint8_t)(1U << (idx % 8));
        if (bitmap[byte_idx] & bit_mask) {
            bitmap[byte_idx] &= ~bit_mask;
            ext2_write_block(fs, bitmap_block, bitmap);
            fs->bgdt[g].bg_free_inodes_count++;
            if (is_dir && fs->bgdt[g].bg_used_dirs_count > 0) {
                fs->bgdt[g].bg_used_dirs_count--;
            }
            fs->sb.s_free_inodes_count++;
            fs->bgdt_dirty = true;
            ext2_sync_bgdt(fs);
        }
    }
    kfree(bitmap);
}

static int ext2_remove_dir_entry(ext2_fs_t *fs, ext2_inode_t *dir_inode, const char *name, uint32_t *out_ino) {
    size_t name_len = strlen(name);
    uint8_t *buf = (uint8_t *)kmalloc(fs->block_size);
    if (!buf) return -ENOMEM;

    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys = ext2_get_file_block(fs, dir_inode, b);
        if (!phys) continue;

        ext2_read_block(fs, phys, buf);
        uint32_t offset = 0;
        ext2_dir_entry_t *prev = NULL;

        while (offset < fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf + offset);
            if (!entry->rec_len) break;

            if (entry->inode != 0 && entry->name_len == name_len &&
                strncmp(entry->name, name, name_len) == 0) {
                if (out_ino) *out_ino = entry->inode;

                if (prev) {
                    prev->rec_len += entry->rec_len;
                } else {
                    entry->inode = 0;
                }

                ext2_write_block(fs, phys, buf);
                kfree(buf);
                return 0;
            }

            prev = entry;
            offset += entry->rec_len;
        }
    }

    kfree(buf);
    return -ENOENT;
}

static bool ext2_dir_is_empty(ext2_fs_t *fs, ext2_inode_t *dir_inode) {
    uint8_t *buf = (uint8_t *)kmalloc(fs->block_size);
    if (!buf) return false;

    uint32_t num_blocks = (dir_inode->i_size + fs->block_size - 1) / fs->block_size;

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint32_t phys = ext2_get_file_block(fs, dir_inode, b);
        if (!phys) continue;

        ext2_read_block(fs, phys, buf);
        uint32_t offset = 0;

        while (offset < fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf + offset);
            if (!entry->rec_len) break;

            if (entry->inode != 0) {
                bool is_dot = (entry->name_len == 1 && entry->name[0] == '.');
                bool is_dotdot = (entry->name_len == 2 && entry->name[0] == '.' && entry->name[1] == '.');
                if (!is_dot && !is_dotdot) {
                    kfree(buf);
                    return false;
                }
            }
            offset += entry->rec_len;
        }
    }

    kfree(buf);
    return true;
}

static int ext2_node_mkdir(vfs_node_t *parent, const char *name, uint32_t mode) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    ext2_node_priv_t *parent_priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = parent_priv->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    uint32_t ino = ext2_alloc_inode(fs, 1);
    if (!ino) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOSPC;
    }

    uint32_t blk = ext2_alloc_block(fs, true);
    ext2_flush_metadata(fs);
    if (!blk) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOSPC;
    }

    uint8_t *dir_buf = (uint8_t *)kmalloc(fs->block_size);
    if (!dir_buf) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOMEM;
    }
    memset(dir_buf, 0, fs->block_size);

    ext2_dir_entry_t *dot = (ext2_dir_entry_t *)dir_buf;
    dot->inode     = ino;
    dot->rec_len   = EXT2_DIR_REC_LEN(1);
    dot->name_len  = 1;
    dot->file_type = EXT2_FT_DIR;
    dot->name[0]   = '.';

    ext2_dir_entry_t *dotdot = (ext2_dir_entry_t *)(dir_buf + dot->rec_len);
    dotdot->inode     = parent_priv->ino;
    dotdot->rec_len   = (uint16_t)(fs->block_size - dot->rec_len);
    dotdot->name_len  = 2;
    dotdot->file_type = EXT2_FT_DIR;
    dotdot->name[0]   = '.';
    dotdot->name[1]   = '.';

    ext2_write_block(fs, blk, dir_buf);
    kfree(dir_buf);

    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(ext2_inode_t));
    new_inode.i_mode        = 0x4000 | (mode & 0777 ? (mode & 0777) : 0755);
    new_inode.i_links_count = 2;
    new_inode.i_size        = fs->block_size;
    new_inode.i_blocks      = fs->block_size / 512;
    new_inode.i_block[0]    = blk;

    ext2_write_inode(fs, ino, &new_inode);

    if (ext2_add_dir_entry(fs, &parent_priv->inode, parent_priv->ino, ino, name, EXT2_FT_DIR) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOSPC;
    }

    parent_priv->inode.i_links_count++;
    ext2_write_inode(fs, parent_priv->ino, &parent_priv->inode);
    spinlock_irqrestore(&fs->lock, flags);
    return 0;
}

static int ext2_node_unlink_unlocked(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    ext2_node_priv_t *parent_priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = parent_priv->fs;

    vfs_node_t *target = ext2_node_lookup_unlocked(parent, name);
    if (!target) return -ENOENT;
    if (target->flags & VFS_DIRECTORY) {
        kfree(target->priv);
        kfree(target);
        return -EISDIR;
    }

    ext2_node_priv_t *tpriv = (ext2_node_priv_t *)target->priv;
    uint32_t target_ino = tpriv->ino;
    ext2_inode_t target_inode = tpriv->inode;
    kfree(tpriv);
    kfree(target);

    int err = ext2_remove_dir_entry(fs, &parent_priv->inode, name, NULL);
    if (err != 0) return err;

    if (target_inode.i_links_count > 0) {
        target_inode.i_links_count--;
    }

    if (target_inode.i_links_count == 0) {
        ext2_free_inode_and_blocks(fs, target_ino, &target_inode, false);
    } else {
        ext2_write_inode(fs, target_ino, &target_inode);
    }

    return 0;
}

static int ext2_node_unlink(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    ext2_fs_t *fs = ((ext2_node_priv_t *)parent->priv)->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);
    int res = ext2_node_unlink_unlocked(parent, name);
    spinlock_irqrestore(&fs->lock, flags);
    return res;
}

static int ext2_node_rmdir_unlocked(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    ext2_node_priv_t *parent_priv = (ext2_node_priv_t *)parent->priv;
    ext2_fs_t *fs = parent_priv->fs;

    vfs_node_t *target = ext2_node_lookup_unlocked(parent, name);
    if (!target) return -ENOENT;
    if (!(target->flags & VFS_DIRECTORY)) {
        kfree(target->priv);
        kfree(target);
        return -ENOTDIR;
    }

    ext2_node_priv_t *tpriv = (ext2_node_priv_t *)target->priv;
    uint32_t target_ino = tpriv->ino;
    ext2_inode_t target_inode = tpriv->inode;
    kfree(tpriv);
    kfree(target);

    if (!ext2_dir_is_empty(fs, &target_inode)) {
        return -ENOTEMPTY;
    }

    int err = ext2_remove_dir_entry(fs, &parent_priv->inode, name, NULL);
    if (err != 0) return err;

    ext2_free_inode_and_blocks(fs, target_ino, &target_inode, true);

    if (parent_priv->inode.i_links_count > 1) {
        parent_priv->inode.i_links_count--;
    }
    ext2_write_inode(fs, parent_priv->ino, &parent_priv->inode);
    return 0;
}

static int ext2_node_rmdir(vfs_node_t *parent, const char *name) {
    if (!parent || !parent->priv || !name) return -EINVAL;
    ext2_fs_t *fs = ((ext2_node_priv_t *)parent->priv)->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);
    int res = ext2_node_rmdir_unlocked(parent, name);
    spinlock_irqrestore(&fs->lock, flags);
    return res;
}

static int ext2_node_rename(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent, const char *new_name) {
    if (!old_parent || !old_parent->priv || !new_parent || !new_parent->priv) return -EINVAL;
    ext2_node_priv_t *old_ppriv = (ext2_node_priv_t *)old_parent->priv;
    ext2_node_priv_t *new_ppriv = (ext2_node_priv_t *)new_parent->priv;
    ext2_fs_t *fs = old_ppriv->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    vfs_node_t *src = ext2_node_lookup_unlocked(old_parent, old_name);
    if (!src) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOENT;
    }

    ext2_node_priv_t *src_priv = (ext2_node_priv_t *)src->priv;
    uint32_t src_ino = src_priv->ino;
    bool src_is_dir = (src->flags & VFS_DIRECTORY) != 0;
    uint8_t file_type = src_is_dir ? EXT2_FT_DIR :
                        ((src->flags & VFS_SYMLINK) ? EXT2_FT_SYMLINK : EXT2_FT_REG_FILE);
    kfree(src_priv);
    kfree(src);

    if (old_ppriv->ino == new_ppriv->ino && strcmp(old_name, new_name) == 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return 0;
    }

    vfs_node_t *dst = ext2_node_lookup_unlocked(new_parent, new_name);
    if (dst) {
        bool dst_is_dir = (dst->flags & VFS_DIRECTORY) != 0;
        kfree(dst->priv);
        kfree(dst);

        if (src_is_dir && !dst_is_dir) {
            spinlock_irqrestore(&fs->lock, flags);
            return -ENOTDIR;
        }
        if (!src_is_dir && dst_is_dir) {
            spinlock_irqrestore(&fs->lock, flags);
            return -EISDIR;
        }

        int rm_err = dst_is_dir ? ext2_node_rmdir_unlocked(new_parent, new_name)
                                : ext2_node_unlink_unlocked(new_parent, new_name);
        if (rm_err != 0) {
            spinlock_irqrestore(&fs->lock, flags);
            return rm_err;
        }
    }

    if (ext2_add_dir_entry(fs, &new_ppriv->inode, new_ppriv->ino, src_ino, new_name, file_type) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOSPC;
    }
    ext2_write_inode(fs, new_ppriv->ino, &new_ppriv->inode);

    ext2_remove_dir_entry(fs, &old_ppriv->inode, old_name, NULL);

    if (src_is_dir && old_ppriv->ino != new_ppriv->ino) {
        ext2_inode_t moved_dir;
        if (ext2_read_inode(fs, src_ino, &moved_dir) == 0 && moved_dir.i_block[0]) {
            uint8_t *blk_buf = (uint8_t *)kmalloc(fs->block_size);
            if (blk_buf && ext2_read_block(fs, moved_dir.i_block[0], blk_buf) == 0) {
                ext2_dir_entry_t *dot = (ext2_dir_entry_t *)blk_buf;
                ext2_dir_entry_t *dotdot = (ext2_dir_entry_t *)(blk_buf + dot->rec_len);
                if (dotdot->name_len == 2 && dotdot->name[0] == '.' && dotdot->name[1] == '.') {
                    dotdot->inode = new_ppriv->ino;
                    ext2_write_block(fs, moved_dir.i_block[0], blk_buf);
                }
            }
            if (blk_buf) kfree(blk_buf);
        }

        if (old_ppriv->inode.i_links_count > 1) old_ppriv->inode.i_links_count--;
        new_ppriv->inode.i_links_count++;
        ext2_write_inode(fs, old_ppriv->ino, &old_ppriv->inode);
        ext2_write_inode(fs, new_ppriv->ino, &new_ppriv->inode);
    }

    spinlock_irqrestore(&fs->lock, flags);
    return 0;
}

static int ext2_node_truncate(vfs_node_t *node, uint64_t length) {
    if (!node || !node->priv) return -EINVAL;
    if (node->flags & VFS_DIRECTORY) return -EISDIR;

    ext2_node_priv_t *priv = (ext2_node_priv_t *)node->priv;
    ext2_fs_t *fs = priv->fs;

    uint64_t flags = spinlock_irqsave(&fs->lock);

    if (length == 0) {
        ext2_free_inode_data_blocks(fs, &priv->inode);
    }

    priv->inode.i_size = (uint32_t)length;
    node->size = length;
    ext2_write_inode(fs, priv->ino, &priv->inode);

    spinlock_irqrestore(&fs->lock, flags);
    return 0;
}

static int ext2_node_link(vfs_node_t *parent, const char *name, vfs_node_t *target) {
    if (!parent || !parent->priv || !name || !target || !target->priv) {
        return -EINVAL;
    }
    if (target->flags & VFS_DIRECTORY) {
        return -EPERM;
    }

    ext2_node_priv_t *ppriv = (ext2_node_priv_t *)parent->priv;
    ext2_node_priv_t *tpriv = (ext2_node_priv_t *)target->priv;
    if (ppriv->fs != tpriv->fs) {
        return -EXDEV;
    }

    ext2_fs_t *fs = ppriv->fs;
    uint64_t flags = spinlock_irqsave(&fs->lock);

    ext2_inode_t target_inode;
    if (ext2_read_inode(fs, tpriv->ino, &target_inode) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -EIO;
    }

    uint8_t file_type = (target->flags & VFS_SYMLINK) ? EXT2_FT_SYMLINK : EXT2_FT_REG_FILE;

    if (ext2_add_dir_entry(fs, &ppriv->inode, ppriv->ino, tpriv->ino, name, file_type) != 0) {
        spinlock_irqrestore(&fs->lock, flags);
        return -ENOSPC;
    }

    target_inode.i_links_count++;
    ext2_write_inode(fs, tpriv->ino, &target_inode);
    tpriv->inode = target_inode;

    ext2_write_inode(fs, ppriv->ino, &ppriv->inode);
    spinlock_irqrestore(&fs->lock, flags);
    return 0;
}

static const vfs_ops_t s_ext2_dir_ops = {
    .open     = NULL,
    .close    = NULL,
    .read     = NULL,
    .write    = NULL,
    .lookup   = ext2_node_lookup,
    .readdir  = ext2_node_readdir,
    .create   = ext2_node_create,
    .mkdir    = ext2_node_mkdir,
    .symlink  = ext2_node_symlink,
    .unlink   = ext2_node_unlink,
    .rmdir    = ext2_node_rmdir,
    .rename   = ext2_node_rename,
    .truncate = ext2_node_truncate,
    .link     = ext2_node_link,
};