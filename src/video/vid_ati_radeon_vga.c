/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- legacy VGA passthrough and banking.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include "cpu.h"
#include <86box/vid_ati_radeon.h>

static uint8_t
radeon_aper_read(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_r[(addr >> 15) & 1];
    return svga_read_linear(addr, &dev->svga);
}

static uint16_t
radeon_aper_readw(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_r[(addr >> 15) & 1];
    return svga_readw_linear(addr, &dev->svga);
}

static uint32_t
radeon_aper_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_r[(addr >> 15) & 1];
    return svga_readl_linear(addr, &dev->svga);
}

static void
radeon_aper_write(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_w[(addr >> 15) & 1];
    svga_write_linear(addr, val, &dev->svga);
}

static void
radeon_aper_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_w[(addr >> 15) & 1];
    svga_writew_linear(addr, val, &dev->svga);
}

static void
radeon_aper_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    addr = (addr & 0x7fffu) + dev->bank_w[(addr >> 15) & 1];
    svga_writel_linear(addr, val, &dev->svga);
}

static uint8_t
radeon_bwin_read(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    return svga_read(addr, &dev->svga);
}

static uint16_t
radeon_bwin_readw(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    return svga_readw(addr, &dev->svga);
}

static uint32_t
radeon_bwin_readl(uint32_t addr, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    return svga_readl(addr, &dev->svga);
}

static void
radeon_bwin_write(uint32_t addr, uint8_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    svga_write(addr, val, &dev->svga);
}

static void
radeon_bwin_writew(uint32_t addr, uint16_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    svga_writew(addr, val, &dev->svga);
}

static void
radeon_bwin_writel(uint32_t addr, uint32_t val, void *priv)
{
    radeon_t *dev = (radeon_t *) priv;

    svga_writel(addr, val, &dev->svga);
}

void
radeon_updatemapping(radeon_t *dev)
{
    svga_t *svga = &dev->svga;

    if (dev->vga_disabled || !(dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_MEM)) {
        mem_mapping_disable(&svga->mapping);
        return;
    }

    switch (svga->gdcreg[6] & 0x0c) {
        case 0x0: /* 128 KB at A0000 */
            mem_mapping_set_handler(&svga->mapping,
                                    radeon_aper_read, radeon_aper_readw, radeon_aper_readl,
                                    radeon_aper_write, radeon_aper_writew, radeon_aper_writel);
            mem_mapping_set_p(&svga->mapping, dev);
            mem_mapping_set_addr(&svga->mapping, 0xa0000, 0x20000);
            svga->banked_mask = 0xffff;
            break;
        case 0x4: /* 64 KB at A0000 */
            mem_mapping_set_handler(&svga->mapping,
                                    radeon_aper_read, radeon_aper_readw, radeon_aper_readl,
                                    radeon_aper_write, radeon_aper_writew, radeon_aper_writel);
            mem_mapping_set_p(&svga->mapping, dev);
            mem_mapping_set_addr(&svga->mapping, 0xa0000, 0x10000);
            svga->banked_mask = 0xffff;
            break;
        case 0x8: /* 32 KB at B0000 */
            mem_mapping_set_handler(&svga->mapping,
                                    radeon_bwin_read, radeon_bwin_readw, radeon_bwin_readl,
                                    radeon_bwin_write, radeon_bwin_writew, radeon_bwin_writel);
            mem_mapping_set_p(&svga->mapping, dev);
            mem_mapping_set_addr(&svga->mapping, 0xb0000, 0x08000);
            svga->banked_mask = 0x7fff;
            break;
        case 0xc: /* 32 KB at B8000 */
            mem_mapping_set_handler(&svga->mapping,
                                    radeon_bwin_read, radeon_bwin_readw, radeon_bwin_readl,
                                    radeon_bwin_write, radeon_bwin_writew, radeon_bwin_writel);
            mem_mapping_set_p(&svga->mapping, dev);
            mem_mapping_set_addr(&svga->mapping, 0xb8000, 0x08000);
            svga->banked_mask = 0x7fff;
            break;
        default:
            break;
    }
}

void
radeon_vga_decode_update(radeon_t *dev)
{
    int vga_io_on = !dev->vga_disabled
        && (dev->pci_regs[PCI_REG_COMMAND] & PCI_COMMAND_IO)
        && !(dev->config_cntl & RADEON_CFG_VGA_IO_DIS);

    io_removehandler(0x03a0, 0x0040,
                     radeon_vga_in, NULL, NULL,
                     radeon_vga_out, NULL, NULL, dev);
    if (vga_io_on) {
        io_sethandler(0x03a0, 0x0040,
                      radeon_vga_in, NULL, NULL,
                      radeon_vga_out, NULL, NULL, dev);
    }
    radeon_updatemapping(dev);
}

static int
radeon_dac_io_gated(const radeon_t *dev, uint16_t addr)
{
    if ((addr < 0x3c6) || (addr > 0x3c9))
        return 0;
    return (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
        && !(dev->dac_cntl & RADEON_DAC_VGA_ADR_EN);
}

uint8_t
radeon_vga_in(uint16_t addr, void *priv)
{
    radeon_t *dev  = (radeon_t *) priv;
    svga_t   *svga = &dev->svga;

    if (((addr & 0xfff0) == 0x3d0 || (addr & 0xfff0) == 0x3b0) && !(svga->miscout & 1))
        addr ^= 0x60;

    if (radeon_dac_io_gated(dev, addr))
        return 0xff;

    switch (addr) {
        case 0x3c6:
            return dev->dac_mask_prog;
        case 0x3d4:
            return svga->crtcreg;
        case 0x3d5:
            if (svga->crtcreg > 0x20)
                return 0xff;
            return svga->crtc[svga->crtcreg];
        default:
            return svga_in(addr, svga);
    }
}

void
radeon_vga_out(uint16_t addr, uint8_t val, void *priv)
{
    radeon_t *dev  = (radeon_t *) priv;
    svga_t   *svga = &dev->svga;
    uint8_t   old;

    if (((addr & 0xfff0) == 0x3d0 || (addr & 0xfff0) == 0x3b0) && !(svga->miscout & 1))
        addr ^= 0x60;

    if (radeon_dac_io_gated(dev, addr))
        return;

    switch (addr) {
        case 0x3c6:
            dev->dac_mask_prog = val;
            radeon_dac_mask_apply(dev);
            return;
        case 0x3cf:
            svga_out(addr, val, svga);
            if ((svga->gdcaddr & 15) == 6)
                radeon_updatemapping(dev);
            return;
        case 0x3d4:
            svga->crtcreg = val & 0x3f;
            return;
        case 0x3d5:
            if (svga->crtcreg > 0x20)
                return;
            if ((svga->crtcreg < 7) && (svga->crtc[0x11] & 0x80))
                return;
            if ((svga->crtcreg == 7) && (svga->crtc[0x11] & 0x80))
                val = (svga->crtc[7] & ~0x10) | (val & 0x10);
            old                       = svga->crtc[svga->crtcreg];
            svga->crtc[svga->crtcreg] = val;
            /* Mirror VGA vertical-display-end into CRTC_V_TOTAL_DISP readback
               for ATI VBIOS extended-to-VGA handoff check. */
            if (svga->crtcreg == 0x07 || svga->crtcreg == 0x12) {
                uint32_t vdisp = svga->crtc[0x12]
                    | ((svga->crtc[7] & 0x02) << 7)
                    | ((svga->crtc[7] & 0x40) << 3);
                dev->crtc_v_total_disp = (dev->crtc_v_total_disp & ~0x07ff0000u)
                    | (vdisp << 16);
            }
            if (old != val) {
                if (svga->crtcreg < 0xe || svga->crtcreg > 0x10) {
                    if ((svga->crtcreg == 0xc) || (svga->crtcreg == 0xd)) {
                        svga->fullchange    = 3;
                        svga->memaddr_latch = ((svga->crtc[0xc] << 8) | svga->crtc[0xd])
                            + ((svga->crtc[8] & 0x60) >> 5);
                    } else {
                        svga->fullchange = svga->monitor->mon_changeframecount;
                        svga_recalctimings(svga);
                    }
                }
            }
            return;
        default:
            svga_out(addr, val, svga);
            return;
    }
}
