#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fs/vfs.h"

void ps2_mouse_init();
void ps2_mouse_irq_handler();

bool mouse_has_data();
bool mouse_is_mouse_file(const vfs_file_t *file);