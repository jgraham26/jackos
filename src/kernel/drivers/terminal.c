#include "drivers/terminal.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include "drivers/klog.h"
#include "boot/multiboot2.h"
#include "boot/bootinfo.h"
#include "kernel.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "drivers/font.h"
#include "mem/kheap.h"

#define PAGE_ALIGN_DOWN(addr) ((addr) & ~(PAGE_SIZE - 1))
#define PAGE_ALIGN_UP(addr)   (((addr) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))

static video_info_t video_info;
static uint8_t *s_vram_fb = NULL;     /* Hardware LFB (WC-mapped MMIO) */
static uint8_t *s_backbuffer = NULL;  /* Cached RAM shadow buffer (never read from VRAM) */

/* Dirty scanline tracking for batched VRAM flushes */
static uint64_t s_dirty_y0 = UINT64_MAX;
static uint64_t s_dirty_y1 = 0;

static bool s_graphics_mode = false;

/* Stateful ANSI CSI parser state */
typedef enum {
    ANSI_NORMAL = 0,
    ANSI_ESC,
    ANSI_CSI
} ansi_state_t;

static ansi_state_t s_ansi_state = ANSI_NORMAL;
static int s_csi_params[8];
static int s_csi_param_count = 0;
static int s_csi_current_param = 0;
static bool s_csi_has_digit = false;

static inline void mark_dirty(uint64_t y0, uint64_t y1) {
    if (y0 < s_dirty_y0) s_dirty_y0 = y0;
    if (y1 > s_dirty_y1) s_dirty_y1 = y1;
}

static void terminal_flush_dirty(void) {
    if (s_graphics_mode || !s_vram_fb || !s_backbuffer || s_dirty_y0 >= s_dirty_y1) {
        s_dirty_y0 = UINT64_MAX;
        s_dirty_y1 = 0;
        return;
    }

    if (s_dirty_y1 > video_info.height) {
        s_dirty_y1 = video_info.height;
    }

    size_t offset = (size_t)(s_dirty_y0 * video_info.pitch);
    size_t bytes  = (size_t)((s_dirty_y1 - s_dirty_y0) * video_info.pitch);
    memcpy(s_vram_fb + offset, s_backbuffer + offset, bytes);

    s_dirty_y0 = UINT64_MAX;
    s_dirty_y1 = 0;
}

void putpixel(uint64_t x, uint64_t y, color_t color) {
    if (x >= video_info.width || y >= video_info.height) return;

    uint8_t *pixel_addr = s_backbuffer + (y * video_info.pitch);

    switch (video_info.bpp) {
    case 32:
        *(uint32_t *)(pixel_addr + (x * 4)) = color.color;
        break;
    case 24: {
        uint8_t *pixel = pixel_addr + (x * 3);
        pixel[0] = color.rgba[0];
        pixel[1] = color.rgba[1];
        pixel[2] = color.rgba[2];
        break;
    }
    case 16: {
        uint16_t *pixel = (uint16_t *)(pixel_addr + (x * 2));
        uint16_t r = (color.rgba[2] >> 3) & 0x1F;
        uint16_t g = (color.rgba[1] >> 2) & 0x3F;
        uint16_t b = (color.rgba[0] >> 3) & 0x1F;
        *pixel = (uint16_t)((r << 11) | (g << 5) | b);
        break;
    }
    default:
        break;
    }
}

static void cursor_toggle_pixels(void) {
    if (!s_backbuffer) return;

    uint64_t cx = video_info.x;
    uint64_t cy = video_info.y;

    uint64_t max_x = (video_info.width / FONT_WIDTH) * FONT_WIDTH;
    uint64_t max_y = (video_info.height / FONT_HEIGHT) * FONT_HEIGHT;
    if (cx >= max_x) cx = (max_x >= FONT_WIDTH) ? (max_x - FONT_WIDTH) : 0;
    if (cy >= max_y) cy = (max_y >= FONT_HEIGHT) ? (max_y - FONT_HEIGHT) : 0;

    for (uint64_t row = 0; row < FONT_HEIGHT; row++) {
        uint8_t *line = s_backbuffer + ((cy + row) * video_info.pitch);
        for (uint64_t col = 0; col < FONT_WIDTH; col++) {
            uint64_t px = cx + col;
            if (px >= video_info.width || (cy + row) >= video_info.height) continue;

            if (video_info.bpp == 32) {
                *(uint32_t *)(line + px * 4) ^= 0x00FFFFFF;
            } else if (video_info.bpp == 24) {
                uint8_t *p = line + px * 3;
                p[0] ^= 0xFF; p[1] ^= 0xFF; p[2] ^= 0xFF;
            } else if (video_info.bpp == 16) {
                *(uint16_t *)(line + px * 2) ^= 0xFFFF;
            }
        }
    }
    mark_dirty(cy, cy + FONT_HEIGHT);
}

static void cursor_hide(void) {
    if (video_info.cursor_drawn) {
        cursor_toggle_pixels();
        video_info.cursor_drawn = false;
    }
}

static void cursor_show(void) {
    if (video_info.cursor_visible && !video_info.cursor_drawn) {
        cursor_toggle_pixels();
        video_info.cursor_drawn = true;
    }
}

void init_terminal(const struct boot_info *info) {
    if (!info || !info->fb.is_present) {
        klog_printf("Error: Framebuffer not present in boot_info\n");
        hcf();
    }

    const struct boot_framebuffer *fb = &info->fb;
    uint64_t total_size  = (uint64_t)fb->pitch * fb->height;
    uintptr_t start_phys = (uintptr_t)PAGE_ALIGN_DOWN(fb->addr);
    uintptr_t end_phys   = (uintptr_t)PAGE_ALIGN_UP(fb->addr + total_size);

    /* Map VRAM with Write-Combining (PTE_WRITETHROUGH selects PAT1 = WC) */
    for (uintptr_t p = start_phys; p < end_phys; p += PAGE_SIZE) {
        vmm_map_page(&kernel_pagemap, hhdm_physical_to_virtual(p), p,
                     PTE_PRESENT | PTE_WRITABLE | PTE_WRITETHROUGH);
    }

    size_t fb_pages = (size_t)((total_size + PAGE_SIZE - 1) / PAGE_SIZE);
    uintptr_t bb_phys = pmm_alloc_frames(fb_pages);
    if (!bb_phys) {
        klog_printf("[TERM] Panic: Failed to allocate %llu pages for backbuffer!\n", (uint64_t)fb_pages);
        hcf();
    }

    s_vram_fb = (uint8_t *)hhdm_physical_to_virtual(fb->addr);
    s_backbuffer = (uint8_t*)hhdm_physical_to_virtual(bb_phys);
    memset(s_backbuffer, 0, (size_t)total_size);
    memset(s_vram_fb, 0, (size_t)total_size);

    vmm_write_cr3(vmm_read_cr3());

    video_info.framebuffer    = s_backbuffer;
    video_info.width          = fb->width;
    video_info.height         = fb->height;
    video_info.pitch          = fb->pitch;
    video_info.bpp            = fb->bpp;
    video_info.x              = 0;
    video_info.y              = 0;
    video_info.fg_color.color = 0x00FFFFFF;
    video_info.bg_color.color = 0x00000000;
    video_info.cursor_visible = true;
    video_info.cursor_drawn   = false;

    cursor_show();
    terminal_flush_dirty();
}

struct multiboot_tag_framebuffer* find_framebuffer_tag(uintptr_t mbi_addr) {
    uint8_t* ptr = (uint8_t*)mbi_addr;

    /* Skip the 8-byte MBI header (total_size + reserved) */
    ptr += 8;

    while (1) {
        struct multiboot_tag* tag = (struct multiboot_tag*)ptr;

        if (tag->type == MULTIBOOT_TAG_TYPE_END) {
            break;
        }

        if (tag->type == MULTIBOOT_TAG_TYPE_FRAMEBUFFER) {
            return (struct multiboot_tag_framebuffer*)tag;
        }

        /* Multiboot2 tags are padded to 8-byte boundaries */
        ptr += ((tag->size + 7) & ~7);
    }

    return NULL;
}

void draw_char_at(char c, uint64_t px, uint64_t py, color_t fg, color_t bg) {
    uint8_t uc = (uint8_t)c;
    if (uc > 127) uc = 0;

    const unsigned char *glyph = font8x8_basic[uc];

    /* Fast path for 32-bpp aligned scanline writes into cached RAM */
    if (video_info.bpp == 32 && px + FONT_WIDTH <= video_info.width && py + FONT_HEIGHT <= video_info.height) {
        for (uint64_t row = 0; row < FONT_HEIGHT; row++) {
            uint8_t bits = glyph[row];
            uint32_t *dst = (uint32_t *)(s_backbuffer + ((py + row) * video_info.pitch) + (px * 4));
            dst[0] = (bits & 0x01) ? fg.color : bg.color;
            dst[1] = (bits & 0x02) ? fg.color : bg.color;
            dst[2] = (bits & 0x04) ? fg.color : bg.color;
            dst[3] = (bits & 0x08) ? fg.color : bg.color;
            dst[4] = (bits & 0x10) ? fg.color : bg.color;
            dst[5] = (bits & 0x20) ? fg.color : bg.color;
            dst[6] = (bits & 0x40) ? fg.color : bg.color;
            dst[7] = (bits & 0x80) ? fg.color : bg.color;
        }
        mark_dirty(py, py + FONT_HEIGHT);
        return;
    }

    for (uint64_t row = 0; row < FONT_HEIGHT; row++) {
        uint8_t row_bits = glyph[row];
        for (uint64_t col = 0; col < FONT_WIDTH; col++) {
            bool pixel_on = (row_bits >> col) & 1;
            putpixel(px + col, py + row, pixel_on ? fg : bg);
        }
    }
    mark_dirty(py, py + FONT_HEIGHT);
}

static void clear_rect(uint64_t x0, uint64_t y0, uint64_t x1, uint64_t y1) {
    if (x1 > video_info.width)  x1 = video_info.width;
    if (y1 > video_info.height) y1 = video_info.height;
    if (x0 >= x1 || y0 >= y1) return;

    if (video_info.bpp == 32 && video_info.bg_color.color == 0) {
        size_t row_bytes = (size_t)((x1 - x0) * 4);
        for (uint64_t y = y0; y < y1; y++) {
            memset(s_backbuffer + (y * video_info.pitch) + (x0 * 4), 0, row_bytes);
        }
    } else {
        for (uint64_t y = y0; y < y1; y++) {
            for (uint64_t x = x0; x < x1; x++) {
                putpixel(x, y, video_info.bg_color);
            }
        }
    }
    mark_dirty(y0, y1);
}

static void terminal_scroll(void) {
    uint64_t usable_height = video_info.height - (video_info.height % FONT_HEIGHT);
    uint64_t line_bytes = video_info.pitch * FONT_HEIGHT;
    uint64_t total_display_bytes = video_info.pitch * usable_height;

    /* Scroll inside fast cached RAM — never read from VRAM */
    memmove(s_backbuffer,
            s_backbuffer + line_bytes,
            (size_t)(total_display_bytes - line_bytes));

    uint64_t bottom_start_y = usable_height - FONT_HEIGHT;
    clear_rect(0, bottom_start_y, video_info.width, bottom_start_y + FONT_HEIGHT);
    mark_dirty(0, usable_height);
}

static void terminal_newline(void) {
    video_info.x = 0;
    video_info.y += FONT_HEIGHT;

    if (video_info.y + FONT_HEIGHT > video_info.height) {
        terminal_scroll();
        video_info.y -= FONT_HEIGHT;
    }
}

static void terminal_backspace(void) {
    if (video_info.x >= FONT_WIDTH) {
        video_info.x -= FONT_WIDTH;
    } else if (video_info.y >= FONT_HEIGHT) {
        video_info.y -= FONT_HEIGHT;
        video_info.x = (video_info.width / FONT_WIDTH) * FONT_WIDTH - FONT_WIDTH;
    } else {
        return;
    }

    draw_char_at(' ', video_info.x, video_info.y, video_info.fg_color, video_info.bg_color);
}

void terminal_clear(void) {
    if (!video_info.framebuffer) return;
    if (s_graphics_mode) return;

    cursor_hide();

    if (video_info.bg_color.color == 0) {
        memset(video_info.framebuffer, 0, (size_t)(video_info.pitch * video_info.height));
    } else {
        clear_rect(0, 0, video_info.width, video_info.height);
    }

    video_info.x = 0;
    video_info.y = 0;
    cursor_show();
}

static void ansi_dispatch_csi(char final_char) {
    uint64_t cols = video_info.width / FONT_WIDTH;
    uint64_t rows = video_info.height / FONT_HEIGHT;
    uint64_t cur_col = video_info.x / FONT_WIDTH;
    uint64_t cur_row = video_info.y / FONT_HEIGHT;

    int p0 = (s_csi_param_count > 0) ? s_csi_params[0] : 0;
    int p1 = (s_csi_param_count > 1) ? s_csi_params[1] : 0;

    switch (final_char) {
        case 'A': { /* Cursor Up */
            uint64_t n = (p0 > 0) ? (uint64_t)p0 : 1;
            cur_row = (cur_row >= n) ? (cur_row - n) : 0;
            video_info.y = cur_row * FONT_HEIGHT;
            break;
        }
        case 'B': { /* Cursor Down */
            uint64_t n = (p0 > 0) ? (uint64_t)p0 : 1;
            cur_row = (cur_row + n < rows) ? (cur_row + n) : (rows - 1);
            video_info.y = cur_row * FONT_HEIGHT;
            break;
        }
        case 'C': { /* Cursor Forward (Right) */
            uint64_t n = (p0 > 0) ? (uint64_t)p0 : 1;
            cur_col = (cur_col + n < cols) ? (cur_col + n) : (cols - 1);
            video_info.x = cur_col * FONT_WIDTH;
            break;
        }
        case 'D': { /* Cursor Backward (Left) */
            uint64_t n = (p0 > 0) ? (uint64_t)p0 : 1;
            cur_col = (cur_col >= n) ? (cur_col - n) : 0;
            video_info.x = cur_col * FONT_WIDTH;
            break;
        }
        case 'G': { /* Cursor Horizontal Absolute (1-based) */
            uint64_t target = (p0 > 0) ? (uint64_t)(p0 - 1) : 0;
            if (target >= cols) target = cols - 1;
            video_info.x = target * FONT_WIDTH;
            break;
        }
        case 'H':
        case 'f': { /* Cursor Position row;col (1-based) */
            uint64_t r = (p0 > 0) ? (uint64_t)(p0 - 1) : 0;
            uint64_t c = (p1 > 0) ? (uint64_t)(p1 - 1) : 0;
            if (r >= rows) r = rows - 1;
            if (c >= cols) c = cols - 1;
            video_info.y = r * FONT_HEIGHT;
            video_info.x = c * FONT_WIDTH;
            break;
        }
        case 'J': { /* Erase in Display */
            if (p0 == 2 || p0 == 3) {
                terminal_clear();
            } else if (p0 == 0) {
                clear_rect(video_info.x, video_info.y, video_info.width, video_info.y + FONT_HEIGHT);
                clear_rect(0, video_info.y + FONT_HEIGHT, video_info.width, video_info.height);
            } else if (p0 == 1) {
                clear_rect(0, 0, video_info.width, video_info.y);
                clear_rect(0, video_info.y, video_info.x + FONT_WIDTH, video_info.y + FONT_HEIGHT);
            }
            break;
        }
        case 'K': { /* Erase in Line (used heavily by ash lineedit) */
            if (p0 == 0) {
                clear_rect(video_info.x, video_info.y, video_info.width, video_info.y + FONT_HEIGHT);
            } else if (p0 == 1) {
                clear_rect(0, video_info.y, video_info.x + FONT_WIDTH, video_info.y + FONT_HEIGHT);
            } else if (p0 == 2) {
                clear_rect(0, video_info.y, video_info.width, video_info.y + FONT_HEIGHT);
            }
            break;
        }
        case 'm': { /* SGR Colors & Reset */
            static const uint32_t ansi_palette[8] = {
                0x00000000, /* Black */
                0x00AA0000, /* Red */
                0x0000AA00, /* Green */
                0x00AA5500, /* Yellow/Brown */
                0x000000AA, /* Blue */
                0x00AA00AA, /* Magenta */
                0x0000AAAA, /* Cyan */
                0x00AAAAAA, /* Light Gray */
            };
            if (s_csi_param_count == 0) {
                video_info.fg_color.color = 0x00FFFFFF;
                video_info.bg_color.color = 0x00000000;
            }
            for (int i = 0; i < s_csi_param_count; i++) {
                int code = s_csi_params[i];
                if (code == 0) {
                    video_info.fg_color.color = 0x00FFFFFF;
                    video_info.bg_color.color = 0x00000000;
                } else if (code >= 30 && code <= 37) {
                    video_info.fg_color.color = ansi_palette[code - 30];
                } else if (code == 39) {
                    video_info.fg_color.color = 0x00FFFFFF;
                } else if (code >= 40 && code <= 47) {
                    video_info.bg_color.color = ansi_palette[code - 40];
                } else if (code == 49) {
                    video_info.bg_color.color = 0x00000000;
                } else if (code >= 90 && code <= 97) {
                    video_info.fg_color.color = ansi_palette[code - 90] | 0x00555555;
                }
            }
            break;
        }
        default:
            break;
    }
}

static void putchar_internal(char c) {
    /* Exact body of your existing putchar() minus cursor_hide()/cursor_show() */
    if (c == '\0') return;

    if (s_ansi_state == ANSI_ESC) {
        if (c == '[') {
            s_ansi_state = ANSI_CSI;
            s_csi_param_count = 0;
            s_csi_current_param = 0;
            s_csi_has_digit = false;
            memset(s_csi_params, 0, sizeof(s_csi_params));
        } else {
            s_ansi_state = ANSI_NORMAL;
        }
        return;
    }

    if (s_ansi_state == ANSI_CSI) {
        if (c >= '0' && c <= '9') {
            s_csi_current_param = s_csi_current_param * 10 + (c - '0');
            s_csi_has_digit = true;
            return;
        }
        if (c == ';') {
            if (s_csi_param_count < 8) {
                s_csi_params[s_csi_param_count++] = s_csi_has_digit ? s_csi_current_param : 0;
            }
            s_csi_current_param = 0;
            s_csi_has_digit = false;
            return;
        }
        if (c == '?' || c == '>') return;
        if (c >= 0x40 && c <= 0x7E) {
            if (s_csi_has_digit && s_csi_param_count < 8) {
                s_csi_params[s_csi_param_count++] = s_csi_current_param;
            }
            ansi_dispatch_csi(c);
            s_ansi_state = ANSI_NORMAL;
            return;
        }
        s_ansi_state = ANSI_NORMAL;
    }

    if (c == '\033') {
        s_ansi_state = ANSI_ESC;
        return;
    }
    if (c == '\b' || c == 127) {
        terminal_backspace();
        return;
    }
    if (c == '\n') {
        terminal_newline();
        return;
    }
    if (c == '\r') {
        video_info.x = 0;
        return;
    }
    if (c == '\t') {
        uint64_t tab_width = FONT_WIDTH * 4;
        uint64_t next_x = ((video_info.x / tab_width) + 1) * tab_width;
        while (video_info.x < next_x && video_info.x + FONT_WIDTH <= video_info.width) {
            draw_char_at(' ', video_info.x, video_info.y, video_info.fg_color, video_info.bg_color);
            video_info.x += FONT_WIDTH;
        }
        if (video_info.x + FONT_WIDTH > video_info.width) {
            terminal_newline();
        }
        return;
    }

    if (video_info.x + FONT_WIDTH > video_info.width) {
        terminal_newline();
    }
    draw_char_at(c, video_info.x, video_info.y, video_info.fg_color, video_info.bg_color);
    video_info.x += FONT_WIDTH;
}

void terminal_tick() {
    if (s_graphics_mode || !s_vram_fb || !s_backbuffer || s_dirty_y0 >= s_dirty_y1) {
        s_dirty_y0 = UINT64_MAX;
        s_dirty_y1 = 0;
        return;
    }

    if (s_dirty_y1 > video_info.height) {
        s_dirty_y1 = video_info.height;
    }

    size_t offset = (size_t)(s_dirty_y0 * video_info.pitch);
    size_t bytes  = (size_t)((s_dirty_y1 - s_dirty_y0) * video_info.pitch);
    memcpy(s_vram_fb + offset, s_backbuffer + offset, bytes);

    s_dirty_y0 = UINT64_MAX;
    s_dirty_y1 = 0;
}

void putchar(char c) {
    cursor_hide();
    putchar_internal(c);
    cursor_show();
}

void puts(const char *str) {
    if (!str) return;
    cursor_hide();
    while (*str) {
        putchar_internal(*str++);
    }
    cursor_show();
}

void terminal_write(const char *buf, size_t len) {
    if (s_graphics_mode) return;
    if (!buf || len == 0) return;
    cursor_hide();
    for (size_t i = 0; i < len; i++) {
        putchar_internal(buf[i]);
    }
    cursor_show();
}

uint16_t terminal_get_cols() {
    return (uint16_t)(video_info.width / FONT_WIDTH);
}

uint16_t terminal_get_rows() {
    return (uint16_t)(video_info.height / FONT_HEIGHT);
}

void terminal_set_graphics_mode(bool enabled) {
    if (s_graphics_mode == enabled) return;
    s_graphics_mode = enabled;

    if (!enabled) {
        /* Returning to KD_TEXT: restore console contents to VRAM */
        mark_dirty(0, video_info.height);
        terminal_flush_dirty();
    }
}

bool terminal_get_graphics_mode(void) {
    return s_graphics_mode;
}