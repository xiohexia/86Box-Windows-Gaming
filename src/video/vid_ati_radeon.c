/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200 / Rage6) -- device shell.
 *
 *          PCI/AGP configuration space, BAR0 (64 MB LFB), BAR1 (256 B I/O),
 *          BAR2 (64 KB MMIO), Memory Controller, PCI GART (AIC) registers,
 *          GPIO DDC2 / EDID, interrupt controller, reset, and PCI/AGP board
 *          definitions.
 */
#define HAVE_STDARG_H
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/plat.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/i2c.h>
#include <86box/vid_ddc.h>
#include "cpu.h"
#include <86box/vid_ati_radeon.h>

#ifdef ENABLE_RADEON_LOG
int radeon_do_log = ENABLE_RADEON_LOG;
#else
int radeon_do_log = 0;
#endif

void
radeon_log(const char *fmt, ...)
{
    va_list ap;

    if (radeon_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}

static video_timings_t timing_radeon_pci = { .type = VIDEO_PCI, .write_b = 2, .write_w = 2, .write_l = 1, .read_b = 20, .read_w = 20, .read_l = 21 };
static video_timings_t timing_radeon_agp = { .type = VIDEO_AGP, .write_b = 2, .write_w = 2, .write_l = 1, .read_b = 20, .read_w = 20, .read_l = 21 };

/* ------------------------------------------------------------------ */
/* Interrupts.                                                         */
/* ------------------------------------------------------------------ */
void
radeon_gen_int_update(radeon_t *dev)
{
    if (dev->gen_int_cntl & dev->gen_int_status)
        pci_set_irq(dev->pci_slot, PCI_INTA, NULL);
    else
        pci_clear_irq(dev->pci_slot, PCI_INTA, NULL);
}

void
radeon_gen_int_raise(radeon_t *dev, uint32_t bit)
{
    dev->gen_int_status |= bit;
    if (dev->gen_int_cntl & bit)
        radeon_gen_int_update(dev);
}

/* ------------------------------------------------------------------ */
/* Linear Framebuffer (BAR0).                                          */
/* ------------------------------------------------------------------ */
static uint8_t
radeon_lfb_readb(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size)
        return 0xff;
    return dev->svga.vram[off];
}

static uint16_t
radeon_lfb_readw(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 1 >= dev->vram_size)
        return 0xffff;
    return *(uint16_t *) &dev->svga.vram[off];
}

static uint32_t
radeon_lfb_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 3 >= dev->vram_size)
        return 0xffffffffu;
    return *(uint32_t *) &dev->svga.vram[off];
}

static void
radeon_lfb_writeb(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off >= dev->vram_size)
        return;
    dev->svga.vram[off]                 = val;
    dev->svga.changedvram[off >> 12]    = changeframecount;
}

static void
radeon_lfb_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 1 >= dev->vram_size)
        return;
    *(uint16_t *) &dev->svga.vram[off]  = val;
    dev->svga.changedvram[off >> 12]    = changeframecount;
}

static void
radeon_lfb_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    uint32_t  off = addr - dev->lfb_base;

    if (off + 3 >= dev->vram_size)
        return;
    *(uint32_t *) &dev->svga.vram[off]  = val;
    dev->svga.changedvram[off >> 12]    = changeframecount;
}

/* ------------------------------------------------------------------ */
/* GPIO DDC2 / EDID bit-bang helper.                                   */
/* ------------------------------------------------------------------ */
static void
radeon_ddc_drive(radeon_t *dev, uint32_t reg, uint32_t clk_a, uint32_t clk_en, uint32_t clk_mask,
                 uint32_t dat_a, uint32_t dat_en, uint32_t dat_mask)
{
    int scl = 1;
    int sda = 1;

    if ((reg & clk_mask) && (reg & clk_en))
        scl = !!(reg & clk_a);
    if ((reg & dat_mask) && (reg & dat_en))
        sda = !!(reg & dat_a);

    i2c_gpio_set(dev->i2c, scl, sda);
}

static uint32_t
radeon_ddc_sense(radeon_t *dev, uint32_t reg, uint32_t clk_y, uint32_t dat_y)
{
    uint32_t val = reg & ~(clk_y | dat_y);

    if (i2c_gpio_get_scl(dev->i2c))
        val |= clk_y;
    if (i2c_gpio_get_sda(dev->i2c))
        val |= dat_y;
    return val;
}

/* ------------------------------------------------------------------ */
/* PCI config read forward declaration (for 0x0f00-0x0fff mirror).     */
/* ------------------------------------------------------------------ */
static uint8_t radeon_pci_read(int func, int addr, int len, void *priv);

/* ------------------------------------------------------------------ */
/* Unified 32-bit MMIO register read / write.                          */
/* ------------------------------------------------------------------ */
static uint32_t
radeon_reg_readl(radeon_t *dev, uint32_t addr)
{
    int handled = 0;

    addr &= 0xfffcu;

    /* PCI config space read-only mirror at 0x0f00 - 0x0fff. */
    if (addr >= RADEON_PCI_CFG_MIRROR_BASE && addr <= RADEON_PCI_CFG_MIRROR_END) {
        int      off = (int) (addr - RADEON_PCI_CFG_MIRROR_BASE);
        uint32_t v   = 0;
        for (int i = 0; i < 4; i++)
            v |= (uint32_t) radeon_pci_read(0, off + i, 1, dev) << (i * 8);
        return v;
    }

    switch (addr) {
        case RADEON_MM_INDEX:
            return dev->mm_index;
        case RADEON_MM_DATA:
            if (dev->mm_index & RADEON_MM_INDEX_MM_APER) {
                uint32_t off = dev->mm_index & RADEON_MM_INDEX_MM_ADDR;
                if (off + 3 < dev->vram_size)
                    return *(uint32_t *) &dev->svga.vram[off];
                return 0xffffffffu;
            } else {
                uint32_t reg = dev->mm_index & 0xfffcu;
                if (reg == RADEON_MM_DATA)
                    return 0;
                return radeon_reg_readl(dev, reg);
            }

        case RADEON_BIOS_0_SCRATCH:
        case RADEON_BIOS_1_SCRATCH:
        case RADEON_BIOS_2_SCRATCH:
        case RADEON_BIOS_3_SCRATCH:
        case RADEON_BIOS_4_SCRATCH:
        case RADEON_BIOS_5_SCRATCH:
        case RADEON_BIOS_6_SCRATCH:
        case RADEON_BIOS_7_SCRATCH:
            return dev->bios_scratch[(addr - RADEON_BIOS_0_SCRATCH) >> 2];

        case RADEON_BUS_CNTL:
            return dev->bus_cntl;
        case RADEON_BUS_CNTL1:
            return dev->bus_cntl1;
        case RADEON_MEM_VGA_WP_SEL:
            return dev->mem_vga_wp_sel;
        case RADEON_MEM_VGA_RP_SEL:
            return dev->mem_vga_rp_sel;

        case RADEON_GEN_INT_CNTL:
            return dev->gen_int_cntl;
        case RADEON_GEN_INT_STATUS:
            return dev->gen_int_status;

        case RADEON_GPIO_VGA_DDC:
            return radeon_ddc_sense(dev, dev->gpio_vga_ddc, RADEON_GPIO_Y_0, RADEON_GPIO_Y_1);
        case RADEON_GPIO_DVI_DDC:
            return dev->gpio_dvi_ddc | RADEON_GPIO_Y_0 | RADEON_GPIO_Y_1;
        case RADEON_GPIO_MONID:
            return radeon_ddc_sense(dev, dev->gpio_monid, RADEON_GPIO_Y_2, RADEON_GPIO_Y_1);
        case RADEON_GPIO_CRT2_DDC:
            return dev->gpio_crt2_ddc | RADEON_GPIO_Y_0 | RADEON_GPIO_Y_1;

        case RADEON_I2C_CNTL_0:
            return dev->i2c_cntl_0;
        case RADEON_I2C_CNTL_1:
            return dev->i2c_cntl_1;
        case RADEON_I2C_DATA:
            return 0;

        case RADEON_CONFIG_CNTL:
            return dev->config_cntl;
        case RADEON_CONFIG_BONDS:
            return dev->config_bonds;
        case RADEON_RBBM_CNTL:
            return dev->rbbm_cntl;
        case RADEON_RBBM_SOFT_RESET:
            return dev->rbbm_soft_reset;
        case RADEON_CONFIG_MEMSIZE:
            return dev->config_memsize;
        case RADEON_CONFIG_APER_0_BASE:
            return dev->lfb_base;
        case RADEON_CONFIG_APER_1_BASE:
            return dev->lfb_base + (RADEON_LFB_SIZE >> 1);
        case RADEON_CONFIG_APER_SIZE:
            return RADEON_LFB_SIZE;
        case RADEON_CONFIG_REG_1_BASE:
            return dev->mmio_base;
        case RADEON_CONFIG_REG_APER_SIZE:
            return RADEON_MMIO_SIZE;
        case RADEON_HOST_PATH_CNTL:
            return dev->host_path_cntl;

        case RADEON_MEM_CNTL:
            return dev->mem_cntl;
        case RADEON_MEM_TIMING_CNTL:
            return dev->mem_timing_cntl;
        case RADEON_MC_FB_LOCATION:
            return dev->mc_fb_location;
        case RADEON_MC_AGP_LOCATION:
            return dev->mc_agp_location;
        case RADEON_MC_STATUS:
            return RADEON_MC_STATUS_IDLE;
        case RADEON_MEM_INIT_LAT_TIMER:
            return dev->mem_init_lat_timer;
        case RADEON_MEM_SDRAM_MODE_REG:
            return dev->mem_sdram_mode_reg;
        case RADEON_MEM_REFRESH_CNTL:
            return dev->mem_refresh_cntl;
        case RADEON_AGP_BASE:
            return dev->agp_base;
        case RADEON_AGP_CNTL:
            return dev->agp_cntl;

        case RADEON_AIC_CNTL:
            return dev->aic_cntl;
        case RADEON_AIC_STAT:
            return 0;
        case RADEON_AIC_PT_BASE:
            return dev->aic_pt_base;
        case RADEON_AIC_LO_ADDR:
            return dev->aic_lo_addr;
        case RADEON_AIC_HI_ADDR:
            return dev->aic_hi_addr;
        case RADEON_AIC_TLB_ADDR:
            return dev->aic_tlb_addr;
        case RADEON_AIC_TLB_DATA:
            return dev->aic_tlb_data;

        /* Surface aperture windows */
        case RADEON_SURFACE_CNTL:
            return dev->surface_cntl;

        /* RBBM status: 64 FIFO slots free, GUI idle */
        case RADEON_RBBM_STATUS:
            return RADEON_RBBM_FIFOCNT_IDLE;

        /* CP registers (Phase 1 idle stubs) */
        case RADEON_CP_RB_BASE:
            return dev->cp_rb_base;
        case RADEON_CP_RB_CNTL:
            return dev->cp_rb_cntl;
        case RADEON_CP_RB_RPTR_ADDR:
            return dev->cp_rb_rptr_addr;
        case RADEON_CP_RB_RPTR:
            return dev->cp_rb_rptr;
        case RADEON_CP_RB_WPTR:
            return dev->cp_rb_wptr;
        case RADEON_CP_RB_WPTR_DELAY:
            return dev->cp_rb_wptr_delay;
        case RADEON_CP_IB_BASE:
            return dev->cp_ib_base;
        case RADEON_CP_IB_BUFSZ:
            return dev->cp_ib_bufsz;
        case RADEON_CP_CSQ_CNTL:
            return dev->cp_csq_cntl;
        case RADEON_CP_ME_CNTL:
            return dev->cp_me_cntl;
        case RADEON_CP_ME_RAM_ADDR:
            return dev->cp_me_ram_addr;
        case RADEON_CP_ME_RAM_RADDR:
            return dev->cp_me_ram_raddr;
        case RADEON_CP_STAT:
            return 0; /* all CP pipelines idle */
        case RADEON_CP_CSQ_STAT:
            return 0;
        case RADEON_SCRATCH_UMSK:
            return dev->scratch_umsk;
        case RADEON_SCRATCH_ADDR:
            return dev->scratch_addr;

        default:
            break;
    }

    if (addr >= RADEON_SURFACE0_LOWER_BOUND && addr < RADEON_SURFACE0_LOWER_BOUND + RADEON_NUM_SURFACES * 16u) {
        uint32_t idx = (addr - RADEON_SURFACE0_LOWER_BOUND) >> 4;
        uint32_t sub = (addr - RADEON_SURFACE0_LOWER_BOUND) & 0x0cu;
        if (sub == 0)
            return dev->surf_lower[idx];
        if (sub == 4)
            return dev->surf_upper[idx];
        if (sub == 8)
            return dev->surf_info[idx];
        return 0;
    }

    if (addr >= RADEON_SCRATCH_REG0 && addr <= RADEON_SCRATCH_REG7)
        return dev->scratch_reg[(addr - RADEON_SCRATCH_REG0) >> 2];

    uint32_t val = radeon_display_read(dev, addr, &handled);
    if (handled)
        return val;

    val = radeon_2d_read(dev, addr, &handled);
    if (handled)
        return val;

    if (radeon_do_log) {
        static uint8_t logged_r[16384];
        uint32_t       slot = (addr >> 2) & 16383u;
        if (!logged_r[slot]) {
            logged_r[slot] = 1;
            radeon_log("RADEON R100: unhandled RD reg 0x%04x\n", addr);
        }
    }
    return 0;
}

static void
radeon_reg_writel(radeon_t *dev, uint32_t addr, uint32_t val)
{
    addr &= 0xfffcu;

    switch (addr) {
        case RADEON_MM_INDEX:
            dev->mm_index = val & (RADEON_MM_INDEX_MM_APER | RADEON_MM_INDEX_MM_ADDR);
            return;
        case RADEON_MM_DATA:
            if (dev->mm_index & RADEON_MM_INDEX_MM_APER) {
                uint32_t off = dev->mm_index & RADEON_MM_INDEX_MM_ADDR;
                if (off + 3 < dev->vram_size) {
                    *(uint32_t *) &dev->svga.vram[off] = val;
                    dev->svga.changedvram[off >> 12]   = changeframecount;
                }
            } else {
                uint32_t reg = dev->mm_index & 0xfffcu;
                if (reg != RADEON_MM_DATA)
                    radeon_reg_writel(dev, reg, val);
            }
            return;

        case RADEON_BIOS_0_SCRATCH:
        case RADEON_BIOS_1_SCRATCH:
        case RADEON_BIOS_2_SCRATCH:
        case RADEON_BIOS_3_SCRATCH:
        case RADEON_BIOS_4_SCRATCH:
        case RADEON_BIOS_5_SCRATCH:
        case RADEON_BIOS_6_SCRATCH:
        case RADEON_BIOS_7_SCRATCH:
            dev->bios_scratch[(addr - RADEON_BIOS_0_SCRATCH) >> 2] = val;
            return;

        case RADEON_BUS_CNTL:
            dev->bus_cntl = val;
            return;
        case RADEON_BUS_CNTL1:
            dev->bus_cntl1 = val;
            return;
        case RADEON_MEM_VGA_WP_SEL:
            dev->mem_vga_wp_sel = val;
            radeon_update_banking(dev);
            return;
        case RADEON_MEM_VGA_RP_SEL:
            dev->mem_vga_rp_sel = val;
            radeon_update_banking(dev);
            return;

        case RADEON_GEN_INT_CNTL:
            dev->gen_int_cntl = val;
            radeon_gen_int_update(dev);
            return;
        case RADEON_GEN_INT_STATUS:
            dev->gen_int_status &= ~val;
            if (val & RADEON_SW_INT_TEST)
                dev->gen_int_status &= ~RADEON_SW_INT_TEST;
            radeon_gen_int_update(dev);
            return;

        case RADEON_GPIO_VGA_DDC:
            dev->gpio_vga_ddc = val;
            radeon_ddc_drive(dev, val,
                             RADEON_GPIO_A_0, RADEON_GPIO_EN_0, RADEON_GPIO_MASK_0,
                             RADEON_GPIO_A_1, RADEON_GPIO_EN_1, RADEON_GPIO_MASK_1);
            return;
        case RADEON_GPIO_DVI_DDC:
            dev->gpio_dvi_ddc = val;
            return;
        case RADEON_GPIO_MONID:
            dev->gpio_monid = val;
            radeon_ddc_drive(dev, val,
                             RADEON_GPIO_A_2, RADEON_GPIO_EN_2, RADEON_GPIO_MASK_2,
                             RADEON_GPIO_A_1, RADEON_GPIO_EN_1, RADEON_GPIO_MASK_1);
            return;
        case RADEON_GPIO_CRT2_DDC:
            dev->gpio_crt2_ddc = val;
            return;

        case RADEON_I2C_CNTL_0:
            dev->i2c_cntl_0 = val & ~0x00001007u;
            if (val & (1u << 12)) /* I2C_GO -> immediate NACK on empty bus */
                dev->i2c_cntl_0 |= 0x03u;
            return;
        case RADEON_I2C_CNTL_1:
            dev->i2c_cntl_1 = val;
            return;
        case RADEON_I2C_DATA:
            return;

        case RADEON_CONFIG_CNTL: {
            uint32_t old = dev->config_cntl;
            dev->config_cntl = val;
            if ((old ^ val) & RADEON_CFG_VGA_IO_DIS)
                radeon_vga_decode_update(dev);
            return;
        }
        case RADEON_RBBM_CNTL:
            dev->rbbm_cntl = val;
            return;
        case RADEON_RBBM_SOFT_RESET:
            dev->rbbm_soft_reset = val;
            if (val & RADEON_SOFT_RESET_E2)
                radeon_2d_reset(dev);
            return;
        case RADEON_CONFIG_MEMSIZE:
            dev->config_memsize = val & 0x1fffffffu;
            return;
        case RADEON_HOST_PATH_CNTL:
            dev->host_path_cntl = val & ~RADEON_HDP_SOFT_RESET;
            return;

        case RADEON_MEM_CNTL:
            dev->mem_cntl = val;
            return;
        case RADEON_MEM_TIMING_CNTL:
            dev->mem_timing_cntl = val;
            return;
        case RADEON_MC_FB_LOCATION:
            dev->mc_fb_location = val;
            if (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
                svga_recalctimings(&dev->svga);
            return;
        case RADEON_MC_AGP_LOCATION:
            dev->mc_agp_location = val;
            return;
        case RADEON_MEM_INIT_LAT_TIMER:
            dev->mem_init_lat_timer = val;
            return;
        case RADEON_MEM_SDRAM_MODE_REG:
            dev->mem_sdram_mode_reg = val;
            return;
        case RADEON_MEM_REFRESH_CNTL:
            dev->mem_refresh_cntl = val;
            return;
        case RADEON_AGP_BASE:
            dev->agp_base = val;
            return;
        case RADEON_AGP_CNTL:
            dev->agp_cntl = val;
            return;

        case RADEON_AIC_CNTL:
            dev->aic_cntl = val;
            return;
        case RADEON_AIC_PT_BASE:
            dev->aic_pt_base = val;
            return;
        case RADEON_AIC_LO_ADDR:
            dev->aic_lo_addr = val;
            return;
        case RADEON_AIC_HI_ADDR:
            dev->aic_hi_addr = val;
            return;
        case RADEON_AIC_TLB_ADDR:
            dev->aic_tlb_addr = val;
            return;
        case RADEON_AIC_TLB_DATA:
            dev->aic_tlb_data = val;
            return;

        case RADEON_SURFACE_CNTL:
            dev->surface_cntl = val;
            return;

        /* CP registers (Phase 1 storage; Phase 2 executes ring/IB) */
        case RADEON_CP_RB_BASE:
            dev->cp_rb_base = val;
            return;
        case RADEON_CP_RB_CNTL:
            dev->cp_rb_cntl = val;
            return;
        case RADEON_CP_RB_RPTR_ADDR:
            dev->cp_rb_rptr_addr = val;
            return;
        case RADEON_CP_RB_RPTR_WR:
            dev->cp_rb_rptr = val;
            return;
        case RADEON_CP_RB_WPTR:
            dev->cp_rb_wptr = val;
            /* Phase 1 stub: keep RPTR caught up so drivers don't spin waiting on CP drain. */
            dev->cp_rb_rptr = val;
            return;
        case RADEON_CP_RB_WPTR_DELAY:
            dev->cp_rb_wptr_delay = val;
            return;
        case RADEON_CP_IB_BASE:
            dev->cp_ib_base = val;
            return;
        case RADEON_CP_IB_BUFSZ:
            dev->cp_ib_bufsz = val;
            return;
        case RADEON_CP_CSQ_CNTL:
            dev->cp_csq_cntl = val;
            return;
        case RADEON_CP_ME_CNTL:
            dev->cp_me_cntl = val;
            return;
        case RADEON_CP_ME_RAM_ADDR:
            dev->cp_me_ram_addr = val & 0xffu;
            return;
        case RADEON_CP_ME_RAM_RADDR:
            dev->cp_me_ram_raddr = val & 0xffu;
            return;
        case RADEON_CP_ME_RAM_DATAH:
            return;
        case RADEON_CP_ME_RAM_DATAL:
            dev->cp_me_ram_addr = (dev->cp_me_ram_addr + 1u) & 0xffu;
            return;
        case RADEON_SCRATCH_UMSK:
            dev->scratch_umsk = val;
            return;
        case RADEON_SCRATCH_ADDR:
            dev->scratch_addr = val;
            return;

        default:
            break;
    }

    if (addr >= RADEON_SURFACE0_LOWER_BOUND && addr < RADEON_SURFACE0_LOWER_BOUND + RADEON_NUM_SURFACES * 16u) {
        uint32_t idx = (addr - RADEON_SURFACE0_LOWER_BOUND) >> 4;
        uint32_t sub = (addr - RADEON_SURFACE0_LOWER_BOUND) & 0x0cu;
        if (sub == 0)
            dev->surf_lower[idx] = val;
        else if (sub == 4)
            dev->surf_upper[idx] = val;
        else if (sub == 8)
            dev->surf_info[idx] = val;
        return;
    }

    if (addr >= RADEON_SCRATCH_REG0 && addr <= RADEON_SCRATCH_REG7) {
        dev->scratch_reg[(addr - RADEON_SCRATCH_REG0) >> 2] = val;
        return;
    }

    if (radeon_display_write(dev, addr, val))
        return;

    if (radeon_2d_write(dev, addr, val))
        return;

    if (radeon_do_log) {
        static uint8_t logged_w[16384];
        uint32_t       slot = (addr >> 2) & 16383u;
        if (!logged_w[slot]) {
            logged_w[slot] = 1;
            radeon_log("RADEON R100: unhandled WR reg 0x%04x = 0x%08x\n", addr, val);
        }
    }
}

/* ------------------------------------------------------------------ */
/* MMIO aperture (BAR2) byte/word/dword handlers.                      */
/* ------------------------------------------------------------------ */
static uint32_t
radeon_mmio_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    return radeon_reg_readl(dev, addr & (RADEON_MMIO_SIZE - 1u));
}

static uint16_t
radeon_mmio_readw(uint32_t addr, void *priv)
{
    uint32_t v     = radeon_mmio_readl(addr & ~3u, priv);
    int      shift = (int) ((addr & 2u) * 8u);
    return (uint16_t) (v >> shift);
}

static uint8_t
radeon_mmio_readb(uint32_t addr, void *priv)
{
    uint32_t v     = radeon_mmio_readl(addr & ~3u, priv);
    int      shift = (int) ((addr & 3u) * 8u);
    return (uint8_t) (v >> shift);
}

static void
radeon_mmio_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    radeon_reg_writel(dev, addr & (RADEON_MMIO_SIZE - 1u), val);
}

static void
radeon_mmio_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  reg   = addr & (RADEON_MMIO_SIZE - 1u) & ~3u;
    int       shift = (int) ((addr & 2u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_mmio_writeb(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  reg   = addr & (RADEON_MMIO_SIZE - 1u) & ~3u;
    int       shift = (int) ((addr & 3u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

/* ------------------------------------------------------------------ */
/* I/O register aperture (BAR1, 256 bytes mirroring 0x0000 - 0x00ff).  */
/* ------------------------------------------------------------------ */
static uint32_t
radeon_io_readl(uint16_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    return radeon_reg_readl(dev, (uint32_t) (addr - dev->io_mapped_base) & 0xffu);
}

static uint16_t
radeon_io_readw(uint16_t addr, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  v     = radeon_reg_readl(dev, off & ~3u);
    int       shift = (int) ((off & 2u) * 8u);
    return (uint16_t) (v >> shift);
}

static uint8_t
radeon_io_readb(uint16_t addr, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  v     = radeon_reg_readl(dev, off & ~3u);
    int       shift = (int) ((off & 3u) * 8u);
    return (uint8_t) (v >> shift);
}

static void
radeon_io_writel(uint16_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    radeon_reg_writel(dev, (uint32_t) (addr - dev->io_mapped_base) & 0xffu, val);
}

static void
radeon_io_writew(uint16_t addr, uint16_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  reg   = off & ~3u;
    int       shift = (int) ((off & 2u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_io_writeb(uint16_t addr, uint8_t val, void *priv)
{
    radeon_t *dev   = (radeon_t *) priv;
    uint32_t  off   = (uint32_t) (addr - dev->io_mapped_base) & 0xffu;
    uint32_t  reg   = off & ~3u;
    int       shift = (int) ((off & 3u) * 8u);
    uint32_t  cur   = radeon_reg_readl(dev, reg);
    cur             = (cur & ~(0xffu << shift)) | ((uint32_t) val << shift);
    radeon_reg_writel(dev, reg, cur);
}

static void
radeon_io_remove(radeon_t *dev)
{
    if (dev->io_mapped) {
        io_removehandler((uint16_t) dev->io_mapped_base, RADEON_IO_SIZE,
                         radeon_io_readb, radeon_io_readw, radeon_io_readl,
                         radeon_io_writeb, radeon_io_writew, radeon_io_writel, dev);
        dev->io_mapped = 0;
    }
}

static void
radeon_io_set(radeon_t *dev)
{
    radeon_io_remove(dev);
    if ((dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_IO) && dev->io_base) {
        dev->io_mapped_base = dev->io_base & 0xff00u;
        io_sethandler((uint16_t) dev->io_mapped_base, RADEON_IO_SIZE,
                      radeon_io_readb, radeon_io_readw, radeon_io_readl,
                      radeon_io_writeb, radeon_io_writew, radeon_io_writel, dev);
        dev->io_mapped = 1;
    }
    radeon_vga_decode_update(dev);
}

static void
radeon_update_mappings(radeon_t *dev)
{
    int mem_en = !!(dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_MEM);

    if (mem_en && dev->lfb_base) {
        mem_mapping_set_addr(&dev->lfb_mapping, dev->lfb_base, RADEON_LFB_SIZE);
        mem_mapping_enable(&dev->lfb_mapping);
    } else {
        mem_mapping_disable(&dev->lfb_mapping);
    }

    if (mem_en && dev->mmio_base) {
        mem_mapping_set_addr(&dev->mmio_mapping, dev->mmio_base, RADEON_MMIO_SIZE);
        mem_mapping_enable(&dev->mmio_mapping);
    } else {
        mem_mapping_disable(&dev->mmio_mapping);
    }

    radeon_updatemapping(dev);
}

/* ------------------------------------------------------------------ */
/* PCI Configuration Space.                                            */
/* ------------------------------------------------------------------ */
static uint8_t
radeon_pci_read(UNUSED(int func), int addr, UNUSED(int len), void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    switch (addr) {
        case PCI_REG_VENDOR_ID_L:
            return RADEON_PCI_VENDOR & 0xff;
        case PCI_REG_VENDOR_ID_H:
            return RADEON_PCI_VENDOR >> 8;
        case PCI_REG_DEVICE_ID_L:
            return dev->pci_device_id & 0xff;
        case PCI_REG_DEVICE_ID_H:
            return dev->pci_device_id >> 8;
        case PCI_REG_COMMAND:
            return dev->pci_regs[PCI_REG_COMMAND];
        case PCI_REG_COMMAND_H:
            return dev->pci_regs[PCI_REG_COMMAND_H];
        case PCI_REG_STATUS_L:
            if (dev->is_agp)
                return PCI_STATUS_L_CAPAB | PCI_STATUS_L_66MHZ | PCI_STATUS_L_FAST_B2B;
            return PCI_STATUS_L_CAPAB | PCI_STATUS_L_FAST_B2B;
        case PCI_REG_STATUS_H:
            return PCI_DEVSEL_MEDIUM;
        case PCI_REG_REVISION:
            return 0x00;
        case PCI_REG_PROG_IF:
            return 0x00;
        case PCI_REG_SUBCLASS:
            return dev->vga_disabled ? 0x80 : 0x00;
        case PCI_REG_CLASS:
            return 0x03;
        case PCI_REG_CACHELINE_SIZE:
        case PCI_REG_LATENCY_TIMER:
            return dev->pci_regs[addr];
        case PCI_REG_HEADER_TYPE:
            return 0x00;

        /* BAR0: 64 MB prefetchable LFB */
        case PCI_REG_BAR0_BYTE0:
            return 0x08;
        case PCI_REG_BAR0_BYTE1:
        case PCI_REG_BAR0_BYTE2:
            return 0x00;
        case PCI_REG_BAR0_BYTE3:
            return (dev->lfb_base >> 24) & 0xff;

        /* BAR1: 256-byte I/O block */
        case PCI_REG_BAR1_BYTE0:
            return 0x01;
        case PCI_REG_BAR1_BYTE1:
            return (dev->io_base >> 8) & 0xff;
        case PCI_REG_BAR1_BYTE2:
            return (dev->io_base >> 16) & 0xff;
        case PCI_REG_BAR1_BYTE3:
            return (dev->io_base >> 24) & 0xff;

        /* BAR2: 64 KB MMIO register block */
        case 0x18:
        case 0x19:
            return 0x00;
        case 0x1a:
            return (dev->mmio_base >> 16) & 0xff;
        case 0x1b:
            return (dev->mmio_base >> 24) & 0xff;

        /* Subsystem Vendor / Device ID */
        case 0x2c:
            return dev->pci_subsys_vendor & 0xff;
        case 0x2d:
            return dev->pci_subsys_vendor >> 8;
        case 0x2e:
            return dev->pci_subsys_id & 0xff;
        case 0x2f:
            return dev->pci_subsys_id >> 8;

        /* Expansion ROM BAR (128 KB alignment) */
        case PCI_REG_ROM_BAR_BYTE0:
            return dev->has_bios_rom ? (dev->pci_regs[PCI_REG_ROM_BAR_BYTE0] & 0x01) : 0x00;
        case PCI_REG_ROM_BAR_BYTE1:
            return 0x00;
        case PCI_REG_ROM_BAR_BYTE2:
            return dev->has_bios_rom ? dev->pci_regs[PCI_REG_ROM_BAR_BYTE2] : 0x00;
        case PCI_REG_ROM_BAR_BYTE3:
            return dev->has_bios_rom ? dev->pci_regs[PCI_REG_ROM_BAR_BYTE3] : 0x00;

        case PCI_REG_CAPS_PTR:
            return dev->is_agp ? RADEON_PCI_CAP_PTR : RADEON_AGP_NEXT_PTR;
        case PCI_REG_INT_LINE:
            return dev->pci_regs[PCI_REG_INT_LINE];
        case PCI_REG_INT_PIN:
            return PCI_INTA;
        case PCI_REG_MIN_GRANT:
            return 0x08;
        case PCI_REG_MAX_LAT:
            return 0x00;

        /* AGP capability (AGP board only) */
        case 0x50:
            return dev->is_agp ? RADEON_AGP_CAP_ID : 0x00;
        case 0x51:
            return dev->is_agp ? RADEON_AGP_NEXT_PTR : 0x00;
        case 0x52:
            return dev->is_agp ? RADEON_AGP_REV : 0x00;
        case 0x53:
            return 0x00;
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57:
            return dev->is_agp ? (uint8_t) (RADEON_AGP_STATUS >> ((addr - 0x54) * 8)) : 0x00;
        case 0x58:
        case 0x59:
        case 0x5a:
        case 0x5b:
            if (!dev->is_agp)
                return 0x00;
            return (dev->pci_regs[addr] | (uint8_t) (RADEON_AGP_COMMAND_SBA_EN >> ((addr - 0x58) * 8))) & 0xff;

        /* Power Management capability */
        case 0x5c:
            return RADEON_PMI_CAP_ID;
        case 0x5d:
            return 0x00;
        case 0x5e:
            return RADEON_PMI_PMC & 0xff;
        case 0x5f:
            return RADEON_PMI_PMC >> 8;
        case 0x60:
            return dev->pci_regs[addr] & 0x03;

        default:
            return 0x00;
    }
}

static void
radeon_pci_write(UNUSED(int func), int addr, UNUSED(int len), uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    switch (addr) {
        case PCI_REG_COMMAND:
            dev->pci_regs[PCI_REG_COMMAND] = val & 0x27;
            radeon_update_mappings(dev);
            radeon_io_set(dev);
            break;
        case PCI_REG_COMMAND_H:
            dev->pci_regs[PCI_REG_COMMAND_H] = val & PCI_COMMAND_H_FAST_B2B;
            break;
        case PCI_REG_CACHELINE_SIZE:
        case PCI_REG_LATENCY_TIMER:
            dev->pci_regs[addr] = val;
            break;
        case PCI_REG_BAR0_BYTE3:
            dev->lfb_base = ((uint32_t) val << 24) & ~(RADEON_LFB_SIZE - 1u);
            radeon_update_mappings(dev);
            break;
        case PCI_REG_BAR1_BYTE1:
            dev->io_base = ((dev->io_base & 0xffff00ffu) | ((uint32_t) val << 8)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case PCI_REG_BAR1_BYTE2:
            dev->io_base = ((dev->io_base & 0xff00ffffu) | ((uint32_t) val << 16)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case PCI_REG_BAR1_BYTE3:
            dev->io_base = ((dev->io_base & 0x00ffffffu) | ((uint32_t) val << 24)) & 0xffffff00u;
            radeon_io_set(dev);
            break;
        case 0x1a:
            dev->mmio_base = ((dev->mmio_base & 0xff00ffffu) | ((uint32_t) val << 16)) & 0xffff0000u;
            radeon_update_mappings(dev);
            break;
        case 0x1b:
            dev->mmio_base = ((dev->mmio_base & 0x00ffffffu) | ((uint32_t) val << 24)) & 0xffff0000u;
            radeon_update_mappings(dev);
            break;
        case PCI_REG_ROM_BAR_BYTE0:
        case PCI_REG_ROM_BAR_BYTE2:
        case PCI_REG_ROM_BAR_BYTE3:
            if (!dev->has_bios_rom)
                return;
            dev->pci_regs[addr] = (addr == PCI_REG_ROM_BAR_BYTE2) ? (val & 0xfe) : val;
            if (dev->pci_regs[PCI_REG_ROM_BAR_BYTE0] & 0x01) {
                uint32_t romaddr = ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE3] << 24)
                    | ((uint32_t) dev->pci_regs[PCI_REG_ROM_BAR_BYTE2] << 16);
                mem_mapping_set_addr(&dev->bios_rom.mapping, romaddr, RADEON_ROM_SIZE);
                mem_mapping_enable(&dev->bios_rom.mapping);
            } else {
                mem_mapping_disable(&dev->bios_rom.mapping);
            }
            break;
        case PCI_REG_INT_LINE:
            dev->pci_regs[PCI_REG_INT_LINE] = val;
            break;
        case 0x4c:
        case 0x4d:
            dev->pci_subsys_vendor = (addr == 0x4c)
                ? (uint16_t) ((dev->pci_subsys_vendor & 0xff00u) | val)
                : (uint16_t) ((dev->pci_subsys_vendor & 0x00ffu) | ((uint16_t) val << 8));
            break;
        case 0x4e:
        case 0x4f:
            dev->pci_subsys_id = (addr == 0x4e)
                ? (uint16_t) ((dev->pci_subsys_id & 0xff00u) | val)
                : (uint16_t) ((dev->pci_subsys_id & 0x00ffu) | ((uint16_t) val << 8));
            break;
        case 0x58:
        case 0x59:
        case 0x5a:
        case 0x5b:
            if (dev->is_agp)
                dev->pci_regs[addr] = val & (uint8_t) ((RADEON_AGP_COMMAND_MASK >> ((addr - 0x58) * 8)) & 0xffu);
            break;
        case 0x60:
            dev->pci_regs[addr] = val & 0x03;
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Lifecycle.                                                          */
/* ------------------------------------------------------------------ */
static void
radeon_subsys_straps(radeon_t *dev)
{
    const uint8_t *rom = dev->has_bios_rom ? dev->bios_rom.rom : NULL;

    if (rom && dev->bios_rom.sz >= RADEON_ROM_STRAP_SUBSYS + 4) {
        rom += RADEON_ROM_STRAP_SUBSYS;
        dev->pci_subsys_vendor = (uint16_t) (rom[0] | (rom[1] << 8));
        dev->pci_subsys_id     = (uint16_t) (rom[2] | (rom[3] << 8));
    } else {
        dev->pci_subsys_vendor = RADEON_PCI_VENDOR;
        dev->pci_subsys_id     = 0x0038;
    }
}

static void
radeon_reset(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    radeon_subsys_straps(dev);

    dev->mm_index = 0;
    memset(dev->bios_scratch, 0, sizeof(dev->bios_scratch));
    dev->gen_int_cntl   = 0;
    dev->gen_int_status = RADEON_GUI_IDLE_MASK;
    radeon_gen_int_update(dev);

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[PCI_REG_INT_LINE] = 0xff;
    dev->lfb_base                   = 0;
    dev->io_base                    = 0;
    dev->mmio_base                  = 0;
    radeon_update_mappings(dev);
    radeon_io_set(dev);
    if (dev->has_bios_rom)
        mem_mapping_disable(&dev->bios_rom.mapping);

    dev->bus_cntl        = RADEON_BUS_CNTL_DEFAULT;
    dev->bus_cntl1       = 0;
    dev->config_cntl     = dev->vga_disabled ? RADEON_CFG_VGA_IO_DIS : 0;
    dev->config_bonds    = 0;
    dev->config_memsize  = dev->vram_size & 0x1fffffffu;
    dev->host_path_cntl  = 0;
    dev->rbbm_soft_reset = 0;
    dev->rbbm_cntl       = 0x0000000fu;

    /* R100 128-bit SDR memory controller defaults (2 channels, SDR). */
    dev->mem_cntl           = 0x00000001u; /* 2 channels (128-bit) */
    dev->mem_timing_cntl    = 0x00000000u;
    dev->mc_fb_location     = ((dev->vram_size - 1u) & 0xffff0000u); /* [0 .. vram_size-1] */
    dev->mc_agp_location    = 0x00ffffffu;                           /* disabled by default */
    dev->mem_init_lat_timer = 0x34444444u;
    dev->mem_sdram_mode_reg = 0x20000000u; /* SDR (bit 30 = 0) */
    dev->mem_refresh_cntl   = 0x00000000u;
    dev->agp_base           = 0;
    dev->agp_cntl           = 0x000e0000u;
    dev->aic_cntl           = 0;
    dev->aic_pt_base        = 0;
    dev->aic_lo_addr        = 0;
    dev->aic_hi_addr        = 0;
    dev->aic_tlb_addr       = 0;
    dev->aic_tlb_data       = 0;

    dev->surface_cntl = 0;
    memset(dev->surf_lower, 0, sizeof(dev->surf_lower));
    memset(dev->surf_upper, 0, sizeof(dev->surf_upper));
    memset(dev->surf_info, 0, sizeof(dev->surf_info));

    dev->gpio_vga_ddc  = 0;
    dev->gpio_dvi_ddc  = 0;
    dev->gpio_monid    = 0;
    dev->gpio_crt2_ddc = 0;
    i2c_gpio_set(dev->i2c, 1, 1);
    dev->i2c_cntl_0 = 0;
    dev->i2c_cntl_1 = 0;

    dev->cp_rb_base       = 0;
    dev->cp_rb_cntl       = 0;
    dev->cp_rb_rptr_addr  = 0;
    dev->cp_rb_rptr       = 0;
    dev->cp_rb_wptr       = 0;
    dev->cp_rb_wptr_delay = 0;
    dev->cp_ib_base       = 0;
    dev->cp_ib_bufsz      = 0;
    dev->cp_csq_cntl      = 0;
    dev->cp_me_cntl       = 0;
    dev->cp_me_ram_addr   = 0;
    dev->cp_me_ram_raddr  = 0;
    dev->scratch_umsk     = 0;
    dev->scratch_addr     = 0;
    memset(dev->scratch_reg, 0, sizeof(dev->scratch_reg));

    radeon_display_reset(dev);
    radeon_2d_reset(dev);
    radeon_vga_decode_update(dev);
}

static void *
radeon_init(const device_t *info)
{
    radeon_t   *dev  = calloc(1, sizeof(radeon_t));
    svga_t     *svga = &dev->svga;
    const char *log  = getenv("RADEON_LOG");

    if (log && log[0])
        radeon_do_log = strcmp(log, "0") != 0;

    dev->is_agp        = !!(info->flags & DEVICE_AGP);
    dev->pci_device_id = RADEON_PCI_DEVICE_R100_QD;
    dev->ref_freq_hz   = RADEON_REF_FREQ_HZ;
    dev->vga_disabled  = (device_get_instance() > 1);
    dev->has_bios_rom  = 1;

    int cfg_vram_mb = device_get_config_int("memory");
    if (cfg_vram_mb != 32 && cfg_vram_mb != 64)
        cfg_vram_mb = 64;
    dev->vram_size = (uint32_t) cfg_vram_mb << 20;
    dev->vram_mask = dev->vram_size - 1u;

    video_inform(VIDEO_FLAG_TYPE_SPECIAL, dev->is_agp ? &timing_radeon_agp : &timing_radeon_pci);

    svga_init(info, svga, dev, dev->vram_size,
              radeon_recalctimings,
              radeon_vga_in, radeon_vga_out,
              radeon_hwcursor_draw, NULL);
    svga->vsync_callback     = radeon_vsync_callback;
    svga->vblank_start       = radeon_vblank_start;
    svga->conv_16to32        = radeon_conv_16to32;
    svga->hwcursor.cur_xsize = 64;
    svga->hwcursor.cur_ysize = 64;
    svga->adv_flags |= FLAG_PANNING_ATI;
    timer_add(&dev->vline_timer, radeon_vline_timer, dev, 0);

    dev->i2c = i2c_gpio_init("ddc_ati_radeon");
    dev->ddc = ddc_init_ex(i2c_gpio_get_bus(dev->i2c),
                           ddc_edid_hires_crt, sizeof(ddc_edid_hires_crt));

    mem_mapping_add(&dev->lfb_mapping, 0, 0,
                    radeon_lfb_readb, radeon_lfb_readw, radeon_lfb_readl,
                    radeon_lfb_writeb, radeon_lfb_writew, radeon_lfb_writel,
                    NULL, MEM_MAPPING_EXTERNAL, dev);
    mem_mapping_add(&dev->mmio_mapping, 0, 0,
                    radeon_mmio_readb, radeon_mmio_readw, radeon_mmio_readl,
                    radeon_mmio_writeb, radeon_mmio_writew, radeon_mmio_writel,
                    NULL, MEM_MAPPING_EXTERNAL, dev);
    mem_mapping_disable(&dev->lfb_mapping);
    mem_mapping_disable(&dev->mmio_mapping);

    rom_init(&dev->bios_rom, RADEON_ROM_PATH_7200,
             0xc0000, RADEON_ROM_SIZE, RADEON_ROM_SIZE - 1u, 0, MEM_MAPPING_EXTERNAL);
    mem_mapping_disable(&dev->bios_rom.mapping);

    radeon_reset(dev);

    pci_add_card(dev->is_agp ? PCI_ADD_AGP : PCI_ADD_NORMAL,
                 radeon_pci_read, radeon_pci_write, dev, &dev->pci_slot);

    radeon_log("RADEON R100: initialized (%s, %d MB VRAM, PCI %04x:%04x subsys %04x:%04x)\n",
               dev->is_agp ? "AGP" : "PCI", cfg_vram_mb,
               RADEON_PCI_VENDOR, dev->pci_device_id,
               dev->pci_subsys_vendor, dev->pci_subsys_id);

    return dev;
}

static void
radeon_close(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    radeon_io_remove(dev);
    io_removehandler(0x03a0, 0x0040,
                     radeon_vga_in, NULL, NULL,
                     radeon_vga_out, NULL, NULL, dev);
    ddc_close(dev->ddc);
    i2c_gpio_close(dev->i2c);
    svga_close(&dev->svga);
    free(dev);
}

static int
radeon_available(void)
{
    return rom_present(RADEON_ROM_PATH_7200);
}

static void
radeon_speed_changed(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    svga_recalctimings(&dev->svga);
}

static void
radeon_force_redraw(void *priv)
{
    radeon_t *dev = (radeon_t *) priv;
    dev->svga.fullchange = dev->svga.monitor->mon_changeframecount;
}

/* clang-format off */
static const device_config_t radeon_7200_config[] = {
    {
        .name           = "memory",
        .description    = "Memory size",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 64,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "32 MB", .value = 32 },
            { .description = "64 MB", .value = 64 },
            { .description = ""                   }
        },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};

const device_t ati_radeon_7200_pci_device = {
    .name          = "ATI Radeon 7200 PCI (R100)",
    .internal_name = "ati_radeon_7200_pci",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = radeon_init,
    .close         = radeon_close,
    .reset         = radeon_reset,
    .available     = radeon_available,
    .speed_changed = radeon_speed_changed,
    .force_redraw  = radeon_force_redraw,
    .config        = radeon_7200_config
};

const device_t ati_radeon_7200_agp_device = {
    .name          = "ATI Radeon 7200 AGP (R100)",
    .internal_name = "ati_radeon_7200_agp",
    .flags         = DEVICE_AGP,
    .local         = 0,
    .init          = radeon_init,
    .close         = radeon_close,
    .reset         = radeon_reset,
    .available     = radeon_available,
    .speed_changed = radeon_speed_changed,
    .force_redraw  = radeon_force_redraw,
    .config        = radeon_7200_config
};
/* clang-format on */
