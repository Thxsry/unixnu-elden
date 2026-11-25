#include "PlatformShutdownApi.h"
/* The PCI endpoint for the WiFi driver, over the board's PCIe0 access: config space through a platform hook, the register window mapped by
 * the board, message interrupts raised into the dispatcher. */
#include "lx_pci.h"
#include "lx_plat.h"
#include "nw_board.h"

extern int elden_wifi_runtime_bind(void *consumer);
extern int elden_wifi_runtime_unbind(void *consumer);
extern int elden_wifi_runtime_enable_master(void);
const struct nw_board *nw_board;
struct atomic_notifier_head lx_panic_list;
static struct pci_driver *g_drv;
static struct pci_dev g_dev;
static struct msi_desc g_msi[32];
static struct pci_bus g_bus = { 1 };

int lx_pci_read_config(struct pci_dev *d, int off, int size, u32 *v) { (void)d; return nw_board->cfg_read(off, size, v); }
int lx_pci_write_config(struct pci_dev *d, int off, int size, u32 v) { (void)d; return nw_board->cfg_write(off, size, v); }
int pcie_capability_clear_and_set_word(struct pci_dev *d, int off, u16 clear, u16 set) {
  u32 v; int r = lx_pci_read_config(d, 0x80000000 | off, 2, &v); if (r) return r;
  v = (v & ~(u32)clear) | set; return lx_pci_write_config(d, 0x80000000 | off, 2, v); }
int pci_enable_device(struct pci_dev *d) { (void)d; return 0; }
void pci_disable_device(struct pci_dev *d) { (void)d; }
int pci_is_enabled(struct pci_dev *d) { (void)d; return 1; }
void pci_set_master(struct pci_dev *d) { (void)d; }
int pci_request_region(struct pci_dev *d, int bar, const char *n) { (void)d; (void)bar; (void)n; return 0; }
void pci_release_region(struct pci_dev *d, int bar) { (void)d; (void)bar; }
int pci_assign_resource(struct pci_dev *d, int bar) { (void)d; (void)bar; return 0; }
void *pci_iomap(struct pci_dev *d, int bar, unsigned long max) { (void)d; (void)bar; (void)max; return nw_board->bar; }
void pci_iounmap(struct pci_dev *d, void *p) { (void)d; (void)p; }
unsigned long lx_pci_resource_len(struct pci_dev *d, int bar) { (void)d; (void)bar; return nw_board->bar_len; }
void *lx_ioremap(phys_addr_t pa, size_t n) { (void)n; return nw_board->map_phys ? nw_board->map_phys(pa, n) : (void *)(unsigned long)pa; }

/* MSI: the board programs the endpoint's MSI capability and tells where a vector lands; vectors 0..n-1 become irq numbers base..base+n-1 */
/* SPDX-License-Identifier: GPL-2.0-only */
int pci_alloc_irq_vectors(struct pci_dev *d, unsigned int min, unsigned int max, unsigned int flags) {
  if (!d || !nw_board || !nw_board->cfg_read || !nw_board->cfg_write || !nw_board->msi_target || !min || min > max)
    return -EINVAL;
  if (!(flags & PCI_IRQ_MSI)) return -ENOSPC;
  if (d->nvec || d->msi_enabled) return -EBUSY;
  unsigned raw_cap = nw_board->msi_cap;
  if (raw_cap < 0x40 || raw_cap > 0xfc || (raw_cap & 3) || nw_board->irq_base < 0 || nw_board->irq_base > 0x7fffffe0) return -EINVAL;
  int cap = (int)raw_cap;
  u32 old_ctl = 0, ctl = 0, check = 0, lo = 0, hi = 0, data = 0, old_mask = 0;
  int rc = nw_board->cfg_read(cap, 4, &old_ctl);
  if (rc) return rc;
  if ((old_ctl & 0xff) != 5 || ((old_ctl >> 17) & 7) > 5) return -EINVAL;
  if (old_ctl & (1u << 16)) return -EBUSY;
  unsigned limit = 1u << ((old_ctl >> 17) & 7), n = 1, mme = 0;
  if (limit > max) limit = max;
  if (limit > 32) limit = 32;
  while (n <= limit / 2) { n <<= 1; ++mme; }
  if (n < min) return -ENOSPC;
  unsigned char wide = (unsigned char)((old_ctl >> 23) & 1);
  int masked = (old_ctl >> 24) & 1;
  int data_off = cap + (wide ? 12 : 8), mask_off = data_off + 4;
  if (data_off > 0xfc || (masked && mask_off > 0xfc)) return -EINVAL;
  rc = nw_board->msi_target(&lo, &hi, &data);
  if (rc) return rc;
  if ((!lo && !hi) || (lo & 3) || (!wide && hi) || data > 0xffffu - (n - 1) || (data & (n - 1))) return -ERANGE;
  if (masked && (rc = nw_board->cfg_read(mask_off, 4, &old_mask))) return rc;
  /* Nothing is published until the actual endpoint configuration reads back.
   * The board receiver/IRQ and DMA lifetime must already be owned. */
  if ((rc = nw_board->cfg_write(cap + 4, 4, lo))) goto fail;
  if (wide && (rc = nw_board->cfg_write(cap + 8, 4, hi))) goto fail;
  if ((rc = nw_board->cfg_write(data_off, 2, data))) goto fail;
  u32 wanted_mask = old_mask & ~(n == 32 ? ~0u : (1u << n) - 1);
  if (masked && (rc = nw_board->cfg_write(mask_off, 4, wanted_mask))) goto fail;
  ctl = (old_ctl & ~0x00710000u) | (mme << 20) | (1u << 16);
  if ((rc = nw_board->cfg_write(cap, 4, ctl))) goto fail;
  if ((rc = nw_board->cfg_read(cap, 4, &check))) goto fail;
  if (check != ctl) { rc = -EIO; goto fail; }
  if ((rc = nw_board->cfg_read(cap + 4, 4, &check))) goto fail;
  if (check != lo) { rc = -EIO; goto fail; }
  if (wide) {
    if ((rc = nw_board->cfg_read(cap + 8, 4, &check))) goto fail;
    if (check != hi) { rc = -EIO; goto fail; }
  }
  if ((rc = nw_board->cfg_read(data_off, 2, &check))) goto fail;
  if (check != data) { rc = -EIO; goto fail; }
  if (masked) {
    if ((rc = nw_board->cfg_read(mask_off, 4, &check))) goto fail;
    if (check != wanted_mask) { rc = -EIO; goto fail; }
  }
  if ((rc = elden_wifi_runtime_enable_master())) goto fail;
  for (unsigned i = 0; i < n; i++) {
    g_msi[i].msg.address_lo = lo; g_msi[i].msg.address_hi = hi; g_msi[i].msg.data = data + i;
    g_msi[i].pci.msi_attrib.is_64 = wide;
  }
  d->nvec = n; d->msi_enabled = 1; d->irq = (u32)nw_board->irq_base; return (int)n;
fail:
  /* Best-effort disable is not a restoration/drain claim. The nonzero error
   * must reach the board worker, which retains resources and verifies reset. */
  (void)nw_board->cfg_write(cap, 4, old_ctl & ~(1u << 16));
  return rc;
}
void pci_free_irq_vectors(struct pci_dev *d) {
  if (!d || !d->msi_enabled) return;
  if (!nw_board || !nw_board->cfg_read || !nw_board->cfg_write || nw_board->msi_cap < 0x40 || nw_board->msi_cap > 0xfc || (nw_board->msi_cap & 3)) {
    lx_log(3, "pci: MSI disable failed: %d; retained until board reset", -EINVAL); return;
  }
  int cap = (int)nw_board->msi_cap;
  u32 ctl = 0, check = 0; int rc = nw_board->cfg_read(cap, 4, &ctl);
  if (!rc && (ctl & 0xff) != 5) rc = -EIO;
  if (!rc) rc = nw_board->cfg_write(cap, 4, ctl & ~(1u << 16));
  if (!rc) rc = nw_board->cfg_read(cap, 4, &check);
  if (!rc && check != (ctl & ~(1u << 16))) rc = -EIO;
  if (rc) { lx_log(3, "pci: MSI disable failed: %d; retained until board reset", rc); return; }
  d->nvec = 0; d->msi_enabled = 0;
}

int pci_irq_vector(struct pci_dev *d, unsigned int nr) { (void)d; return nw_board->irq_base + nr; }
struct msi_desc *irq_get_msi_desc(unsigned int irq) { unsigned int i = irq - nw_board->irq_base; return i < 32 ? &g_msi[i] : 0; }

/* the driver is probed once, with the endpoint the board found */
static u32 sub_ctl_after;
int pci_register_driver(struct pci_driver *drv) {
  g_drv = drv;
  memset(&g_dev, 0, sizeof g_dev);
  g_dev.vendor = 0x17cb; g_dev.device = nw_board->device_id; g_dev.dev.name = "wlan0pci"; g_dev.dev.dma_mask = 0xffffffffull;
  device_initialize(&g_dev.dev);
  g_dev.msi_cap = nw_board->msi_cap; g_dev.bus = &g_bus;
  { u32 sub = 0; int rc = nw_board->cfg_read(0x2c, 4, &sub); if (rc) { g_drv = 0; return rc; } g_dev.subsystem_vendor = sub & 0xffff; g_dev.subsystem_device = sub >> 16; }   /* the board file is picked by these */
  /* The endpoint reads host memory in the largest pieces its device control register allows: ask for the smallest (128 bytes). */
  { u32 ctl = 0; int rc = nw_board->cfg_read(0x80000008, 2, &ctl);
    if (!rc && nw_board->device_id != 0x110e) {
      rc = nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u);
      if (!rc) rc = nw_board->cfg_read(0x80000008, 2, &sub_ctl_after);
      if (!rc && sub_ctl_after != (ctl & ~0x7000u)) rc = -EIO;
    } else if (!rc) {
      sub_ctl_after = ctl;
    }
    if (rc) { g_drv = 0; return rc; }
    lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); }
  for (const struct pci_device_id *id = drv->id_table; id && id->vendor; id++) {
    if (id->device != g_dev.device) continue;
    int rc = elden_wifi_runtime_bind(&g_dev.dev);
    if (rc) { g_drv = 0; return rc; }
    rc = drv->probe(&g_dev, id);
    if (rc) {
      int release = elden_wifi_runtime_unbind(&g_dev.dev);
      if (release) lx_log(3, "pci: consumer unbind after failed probe: %d", release);
      g_drv = 0;
    }
    return rc;
  }
  g_drv = 0; return -ENODEV; }
void pci_unregister_driver(struct pci_driver *drv) {
  if (g_drv != drv) return;
  drv->remove(&g_dev);
  int rc = elden_wifi_runtime_unbind(&g_dev.dev);
  if (rc) lx_log(3, "pci: consumer unbind after remove: %d", rc);
  g_drv = 0;
}

/* Platform shutdown retains the driver and buffers until native reset. */
static int elden_shutdown_started,elden_shutdown_result=-EINPROGRESS;
int elden_nw_pci_platform_shutdown(void) {
  if (elden_shutdown_started) return elden_shutdown_result;
  if (!g_drv || !g_drv->shutdown || !pci_get_drvdata(&g_dev)) return -ENODEV;
  elden_shutdown_started=1;
  lx_log(3,"ELDEN_PCI_PLATFORM callback enter");
  g_drv->shutdown(&g_dev);
  lx_log(3,"ELDEN_PCI_PLATFORM callback returned");
  elden_shutdown_result=elden_wifi_runtime_unbind(&g_dev.dev);
  lx_log(3,"ELDEN_PCI_PLATFORM unbind=%d",elden_shutdown_result);
  return elden_shutdown_result;
}
