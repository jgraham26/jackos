#include "fs/mbr.h"
#include "fs/devfs.h"
#include "mem/kheap.h"
#include <string.h>
#include "drivers/klog.h"
#include <stdio.h>

/**
 * Private data structure to hold partition-specific information
 * This is used to maintain the relationship between a partition device
 * and its parent block device, along with the starting LBA offset
 */
typedef struct {
    block_device_t *parent;     /**< Pointer to the parent block device */
    uint32_t start_lba;         /**< Starting Logical Block Address of this partition */
} partition_priv_t;

/**
 * Read blocks from a partition
 * 
 * This function handles reading data from a partition by translating
 * the partition-relative LBA addresses to absolute LBA addresses
 * using the parent device's starting LBA.
 * 
 * @param dev Pointer to the block device (partition)
 * @param lba Logical Block Address relative to this partition
 * @param count Number of blocks to read
 * @param buf Buffer to store the read data
 * @return 0 on success, non-zero on error
 */
static int part_read_blocks(block_device_t *dev, uint64_t lba, uint32_t count, void *buf) {
    // Get the private data structure for this partition
    partition_priv_t *priv = (partition_priv_t *)dev->priv;
    
    // Calculate the absolute LBA by adding the partition's start LBA
    uint64_t absolute_lba = priv->start_lba + lba;
    
    // Delegate the actual read operation to the parent device
    return bdev_read(priv->parent, absolute_lba, count, buf);
}

/**
 * Write blocks to a partition
 * 
 * This function handles writing data to a partition by translating
 * the partition-relative LBA addresses to absolute LBA addresses
 * using the parent device's starting LBA.
 * 
 * @param dev Pointer to the block device (partition)
 * @param lba Logical Block Address relative to this partition
 * @param count Number of blocks to write
 * @param buf Buffer containing data to write
 * @return 0 on success, non-zero on error
 */
static int part_write_blocks(block_device_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    // Get the private data structure for this partition
    partition_priv_t *priv = (partition_priv_t *)dev->priv;
    
    // Calculate the absolute LBA by adding the partition's start LBA
    uint64_t absolute_lba = priv->start_lba + lba;
    
    // Delegate the actual write operation to the parent device
    return bdev_write(priv->parent, absolute_lba, count, buf);
}

/**
 * Block device operations for partitions
 * Defines the read and write functions that will be used for partition devices
 */
static const block_device_ops_t s_partition_ops = {
    .read_blocks  = part_read_blocks,
    .write_blocks = part_write_blocks,
};

/**
 * Scan Master Boot Record (MBR) and register detected partitions
 * 
 * This function reads the MBR from a block device, parses the partition table,
 * and creates individual block devices for each valid partition found.
 * 
 * @param parent_dev Pointer to the parent block device (whole disk)
 * @return 0 on success, -1 on failure
 */
int mbr_scan_and_register(block_device_t *parent_dev) {
    // Validate input parameter
    if (!parent_dev) return -1;

    // Read the first sector (MBR) from the parent device
    mbr_sector_t mbr;
    if (bdev_read(parent_dev, 0, 1, &mbr) != 0) {
        return -1;
    }

    // Verify that this is a valid MBR by checking the boot signature
    if (mbr.boot_signature != 0xAA55) {
        return -1; /* Not a valid MBR */
    }

    // Process each of the four partition entries in the MBR
    for (int i = 0; i < 4; i++) {
        mbr_partition_entry_t *entry = &mbr.partitions[i];
        
        // Skip empty or unused partition entries
        if (entry->system_id == 0 || entry->total_sectors == 0) {
            continue;
        }

        // Allocate memory for the new block device structure
        block_device_t *part_bdev = (block_device_t *)kmalloc(sizeof(block_device_t));
        if (!part_bdev) return -1;

        // Allocate memory for partition-specific private data
        partition_priv_t *priv = (partition_priv_t *)kmalloc(sizeof(partition_priv_t));
        if (!priv) {
            kfree(part_bdev);
            return -1;
        }

        // Initialize the private data structure
        priv->parent = parent_dev;
        priv->start_lba = entry->starting_lba;

        // Initialize the block device structure
        memset(part_bdev, 0, sizeof(block_device_t));
        
        // Generate a unique name for this partition (e.g., "sda1", "hda2")
        snprintf(part_bdev->name, BDEV_NAME_MAX, "%s%d", parent_dev->name, i + 1);
        
        // Copy device properties from the parent
        part_bdev->block_size   = parent_dev->block_size;
        part_bdev->total_blocks = entry->total_sectors;
        part_bdev->ops          = &s_partition_ops;
        part_bdev->priv         = priv;

        // Register the new partition device with the system
        bdev_register(part_bdev);
        
        // Also register with devfs for user-space access
        devfs_register_bdev(part_bdev);

        // Log information about the registered partition
        klog_printf("[MBR] Registered partition %s: LBA %u..%u (type 0x%02X)\n",
                      part_bdev->name, entry->starting_lba,
                      entry->starting_lba + entry->total_sectors - 1,
                      entry->system_id);
    }

    return 0;
}