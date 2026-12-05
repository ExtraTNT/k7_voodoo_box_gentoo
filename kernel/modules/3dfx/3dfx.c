// SPDX-License-Identifier: GPL-2.0
/*
 * 3dfx.c — /dev/3dfx for Glide on 3dfx Voodoo cards.
 *
 * A new, small implementation of the interface that Glide's Linux PCI layer
 * (swlibs/newpci/pcilib/fxlinux.c) expects from the old Device3Dfx driver,
 * which stopped building on kernel 2.6.18 (devfs).  With /dev/3dfx present,
 * Glide does all hardware access through it — no iopl(), no /dev/mem — so a
 * Glide program needs only access to /dev/3dfx (udev: group video).
 *
 * Interface (as Glide uses it):
 *   ioctl _IO('3', 2)               number of cards
 *   ioctl _IOR('3', 3, pio_data)    read PCI config of card .device
 *   ioctl _IOW('3', 4, pio_data)    write PCI config (a few registers only)
 *   ioctl _IOR(0, 0, pio_data)      port in  (1/2/4 bytes)
 *   ioctl _IOW(0, 1, pio_data)      port out (1/2/4 bytes)
 *   mmap(offset = physical address) the card's memory BARs
 *
 * Tighter than the old driver: mmap only inside the cards' memory BARs, port
 * I/O only on the cards' I/O BAR and the VGA ports Glide uses, and config
 * writes never enable bus mastering (the card could then read any RAM).
 *
 * Loaded by udev through the PCI ids below, so only when a Voodoo is present.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>

#define D3DFX_MAX_CARDS 4

/* Glide's struct pioData (i386 layout, 12 bytes) */
struct pio_data {
	short port;
	short size;
	int device;
	void __user *value;
};

#define D3DFX_NUM_CARDS	_IO('3', 2)
#define D3DFX_CFG_READ	_IOR('3', 3, struct pio_data)
#define D3DFX_CFG_WRITE	_IOW('3', 4, struct pio_data)
#define D3DFX_PIO_READ	_IOR(0, 0, struct pio_data)
#define D3DFX_PIO_WRITE	_IOW(0, 1, struct pio_data)

/* VGA ports Glide touches directly (sequencer, misc output, status) */
#define VGA_MISC_W	0x3c2
#define VGA_SEQ_I	0x3c4
#define VGA_SEQ_D	0x3c5
#define VGA_MISC_R	0x3cc
#define VGA_IS1_RC	0x3da

struct d3dfx_card {
	struct pci_dev *pdev;
	resource_size_t io_start, io_len;	/* I/O BAR, 0 if none */
};

static struct d3dfx_card cards[D3DFX_MAX_CARDS];
static int num_cards;
static DEFINE_MUTEX(cards_lock);

static bool size_ok(int size)
{
	return size == 1 || size == 2 || size == 4;
}

/* ── PCI config space ────────────────────────────────────────────────────── */

static long cfg_read(const struct pio_data *d)
{
	struct pci_dev *pdev;
	u32 v;
	int off = d->port, err = 0;

	if (!size_ok(d->size) || off < 0 || off + d->size > 256 || (off & (d->size - 1)))
		return -EINVAL;

	mutex_lock(&cards_lock);
	if (d->device < 0 || d->device >= num_cards) {
		mutex_unlock(&cards_lock);
		return -EINVAL;
	}
	pdev = cards[d->device].pdev;
	switch (d->size) {
	case 1: { u8 b;  err = pci_read_config_byte(pdev, off, &b);  v = b; break; }
	case 2: { u16 w; err = pci_read_config_word(pdev, off, &w);  v = w; break; }
	default: err = pci_read_config_dword(pdev, off, &v);
	}
	mutex_unlock(&cards_lock);
	if (err)
		return -EIO;

	/* the old driver handed out the memory BARs without their flag bits */
	if (d->size == 4 && (off == PCI_BASE_ADDRESS_0 || off == PCI_BASE_ADDRESS_1))
		v &= ~0xfU;

	return copy_to_user(d->value, &v, d->size) ? -EFAULT : 0;
}

/* writable: command, and the SST-1/Voodoo2 init registers 0x40 0x44 0x48 0x54 */
static bool cfg_writable(int dword)
{
	return dword == PCI_COMMAND || dword == 0x40 || dword == 0x44 ||
	       dword == 0x48 || dword == 0x54;
}

static long cfg_write(const struct pio_data *d)
{
	struct pci_dev *pdev;
	u32 v = 0;
	int off = d->port, err = 0;

	if (!size_ok(d->size) || off < 0 || off + d->size > 256 || (off & (d->size - 1)))
		return -EINVAL;
	if (!cfg_writable(off & ~3)) {
		pr_warn_ratelimited("3dfx: refused config write 0x%02x/%d\n", off, d->size);
		return -EPERM;
	}
	if (copy_from_user(&v, d->value, d->size))
		return -EFAULT;

	/* never let the card master the bus */
	if ((off & ~3) == PCI_COMMAND && off <= PCI_COMMAND)
		v &= ~(u32)PCI_COMMAND_MASTER;

	mutex_lock(&cards_lock);
	if (d->device < 0 || d->device >= num_cards) {
		mutex_unlock(&cards_lock);
		return -EINVAL;
	}
	pdev = cards[d->device].pdev;
	switch (d->size) {
	case 1:  err = pci_write_config_byte(pdev, off, v);  break;
	case 2:  err = pci_write_config_word(pdev, off, v);  break;
	default: err = pci_write_config_dword(pdev, off, v);
	}
	mutex_unlock(&cards_lock);
	return err ? -EIO : 0;
}

/* ── port I/O ────────────────────────────────────────────────────────────── */

static bool in_io_bar(unsigned int port, int size)
{
	int i;

	for (i = 0; i < num_cards; i++) {
		const struct d3dfx_card *c = &cards[i];

		if (c->io_len && port >= c->io_start &&
		    port + size <= c->io_start + c->io_len)
			return true;
	}
	return false;
}

static bool vga_port_ok(unsigned int port, int size, bool write)
{
	if (size == 2)				/* index + data in one go */
		return port == VGA_SEQ_I;
	if (size != 1)
		return false;
	switch (port) {
	case VGA_SEQ_I:
	case VGA_SEQ_D:
		return true;
	case VGA_MISC_W:
		return write;
	case VGA_MISC_R:
	case VGA_IS1_RC:
		return !write;
	}
	return false;
}

static bool port_ok(unsigned int port, int size, bool write)
{
	bool ok;

	if (!size_ok(size) || (port & (size - 1)))
		ok = false;
	else {
		mutex_lock(&cards_lock);
		ok = in_io_bar(port, size) || vga_port_ok(port, size, write);
		mutex_unlock(&cards_lock);
	}
	if (!ok)
		pr_warn_ratelimited("3dfx: refused port %s 0x%x/%d\n",
				    write ? "write" : "read", port, size);
	return ok;
}

static long pio_read(const struct pio_data *d)
{
	unsigned int port = (u16)d->port;
	u32 v;

	if (!port_ok(port, d->size, false))
		return -EPERM;
	switch (d->size) {
	case 1:  v = inb(port); break;
	case 2:  v = inw(port); break;
	default: v = inl(port);
	}
	return copy_to_user(d->value, &v, d->size) ? -EFAULT : 0;
}

static long pio_write(const struct pio_data *d)
{
	unsigned int port = (u16)d->port;
	u32 v = 0;

	if (!port_ok(port, d->size, true))
		return -EPERM;
	if (copy_from_user(&v, d->value, d->size))
		return -EFAULT;
	switch (d->size) {
	case 1:  outb(v, port); break;
	case 2:  outw(v, port); break;
	default: outl(v, port);
	}
	return 0;
}

/* ── file operations ─────────────────────────────────────────────────────── */

static long d3dfx_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pio_data d;
	int n;

	if (cmd == D3DFX_NUM_CARDS) {
		mutex_lock(&cards_lock);
		n = num_cards;
		mutex_unlock(&cards_lock);
		return n;
	}
	switch (cmd) {
	case D3DFX_CFG_READ:
	case D3DFX_CFG_WRITE:
	case D3DFX_PIO_READ:
	case D3DFX_PIO_WRITE:
		break;
	default:
		return -ENOTTY;
	}
	if (copy_from_user(&d, (void __user *)arg, sizeof(d)))
		return -EFAULT;

	switch (cmd) {
	case D3DFX_CFG_READ:	return cfg_read(&d);
	case D3DFX_CFG_WRITE:	return cfg_write(&d);
	case D3DFX_PIO_READ:	return pio_read(&d);
	default:		return pio_write(&d);
	}
}

/* Voodoo Banshee / 3 / 4 / 5: BAR1 is the frame buffer -> write-combining */
static bool is_lfb_bar(const struct pci_dev *pdev, int bar)
{
	return bar == 1 && pdev->device >= 0x0003;
}

static int d3dfx_mmap(struct file *file, struct vm_area_struct *vma)
{
	resource_size_t start = (resource_size_t)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;
	pgprot_t prot = vma->vm_page_prot;
	bool found = false;
	int i, bar;

	if (!(vma->vm_flags & VM_SHARED)) {
		pr_warn_ratelimited("3dfx: refused private mmap\n");
		return -EINVAL;
	}

	mutex_lock(&cards_lock);
	for (i = 0; i < num_cards && !found; i++) {
		struct pci_dev *pdev = cards[i].pdev;

		for (bar = 0; bar <= 1 && !found; bar++) {
			resource_size_t s = pci_resource_start(pdev, bar);
			resource_size_t l = pci_resource_len(pdev, bar);

			if (!(pci_resource_flags(pdev, bar) & IORESOURCE_MEM) || !l)
				continue;
			if (start >= s && start + len <= s + l) {
				found = true;
				prot = is_lfb_bar(pdev, bar) ? pgprot_writecombine(prot)
							     : pgprot_noncached(prot);
			}
		}
	}
	mutex_unlock(&cards_lock);
	if (!found) {
		pr_warn_ratelimited("3dfx: refused mmap 0x%llx+0x%lx (not a card BAR)\n",
				    (unsigned long long)start, len);
		return -EPERM;
	}

	return io_remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, len, prot);
}

static int d3dfx_open(struct inode *inode, struct file *file)
{
	return num_cards ? 0 : -ENODEV;
}

static const struct file_operations d3dfx_fops = {
	.owner		= THIS_MODULE,
	.open		= d3dfx_open,
	.unlocked_ioctl	= d3dfx_ioctl,
	.mmap		= d3dfx_mmap,
	.llseek		= noop_llseek,
};

static struct miscdevice d3dfx_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "3dfx",
	.fops	= &d3dfx_fops,
	.mode	= 0660,			/* group: udev rule (video) */
};

/* ── PCI driver ──────────────────────────────────────────────────────────── */

static int d3dfx_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct d3dfx_card *c;
	int bar, err;

	mutex_lock(&cards_lock);
	if (num_cards >= D3DFX_MAX_CARDS) {
		mutex_unlock(&cards_lock);
		return -ENOSPC;
	}
	err = pci_enable_device(pdev);
	if (err) {
		mutex_unlock(&cards_lock);
		return err;
	}
	c = &cards[num_cards];
	c->pdev = pdev;
	c->io_start = c->io_len = 0;
	for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
		if (pci_resource_flags(pdev, bar) & IORESOURCE_IO) {
			c->io_start = pci_resource_start(pdev, bar);
			c->io_len = pci_resource_len(pdev, bar);
			break;
		}
	}
	num_cards++;
	mutex_unlock(&cards_lock);

	if (num_cards == 1) {
		err = misc_register(&d3dfx_misc);
		if (err) {
			mutex_lock(&cards_lock);
			num_cards--;
			mutex_unlock(&cards_lock);
			pci_disable_device(pdev);
			return err;
		}
	}
	dev_info(&pdev->dev, "3dfx %04x:%04x -> /dev/3dfx (card %d)\n",
		 pdev->vendor, pdev->device, num_cards - 1);
	return 0;
}

static void d3dfx_remove(struct pci_dev *pdev)
{
	int i, left;

	mutex_lock(&cards_lock);
	for (i = 0; i < num_cards; i++)
		if (cards[i].pdev == pdev)
			break;
	if (i < num_cards) {
		memmove(&cards[i], &cards[i + 1], (num_cards - i - 1) * sizeof(cards[0]));
		num_cards--;
	}
	left = num_cards;
	mutex_unlock(&cards_lock);

	if (!left)
		misc_deregister(&d3dfx_misc);
	pci_disable_device(pdev);
}

static const struct pci_device_id d3dfx_ids[] = {
	{ PCI_DEVICE(0x121a, 0x0001) },		/* Voodoo Graphics */
	{ PCI_DEVICE(0x121a, 0x0002) },		/* Voodoo2 */
	{ PCI_DEVICE(0x121a, 0x0003) },		/* Voodoo Banshee */
	{ PCI_DEVICE(0x121a, 0x0004) },		/* Voodoo Banshee (Velocity 100) */
	{ PCI_DEVICE(0x121a, 0x0005) },		/* Voodoo3 */
	{ PCI_DEVICE(0x121a, 0x0009) },		/* Voodoo4 / 5 */
	{ }
};
MODULE_DEVICE_TABLE(pci, d3dfx_ids);

static struct pci_driver d3dfx_driver = {
	.name		= "3dfx",
	.id_table	= d3dfx_ids,
	.probe		= d3dfx_probe,
	.remove		= d3dfx_remove,
};
module_pci_driver(d3dfx_driver);

MODULE_DESCRIPTION("/dev/3dfx for Glide (Device3Dfx interface) on 3dfx Voodoo cards");
MODULE_LICENSE("GPL");
