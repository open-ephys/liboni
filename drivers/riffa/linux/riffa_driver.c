// SPDX-License-Identifier: BSD-3-Clause
// ----------------------------------------------------------------------
// Copyright (c) 2016, The Regents of the University of California All
// rights reserved.
// 
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
// 
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
// 
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
// 
//     * Neither the name of The Regents of the University of California
//       nor the names of its contributors may be used to endorse or
//       promote products derived from this software without specific
//       prior written permission.
// 
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL REGENTS OF THE
// UNIVERSITY OF CALIFORNIA BE LIABLE FOR ANY DIRECT, INDIRECT,
// INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
// BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
// OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
// ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR
// TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE
// USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH
// DAMAGE.
// ----------------------------------------------------------------------

/*
 * Filename: riffa_driver.c
 * Version: 2.0
 * Description: Linux PCIe device driver for RIFFA. Uses Linux kernel APIs in
 *  version 2.6.27+ (tested on version 2.6.32 - 3.3.0).
 * Author: Matthew Jacobsen
 * History: @mattj: Initial release. Version 2.0.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/pci.h>
#include <linux/interrupt.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,11,0)
#include <linux/sched.h>
#else
#include <linux/sched/signal.h>
#endif

#include <linux/rwsem.h>
#include <linux/dma-mapping.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <asm/uaccess.h>
#include <asm/div64.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/kref.h>
#include <linux/workqueue.h>
#include "riffa_driver.h"

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("PCIe driver for RIFFA, Linux (2.6.27+)");
MODULE_AUTHOR("Matt Jacobsen, Patrick Lai");

#define CHNL_REG(c, o) ((c<<4) + o)
#if !defined(__LP64__) && !defined(_LP64)
#define BUILD_32 1
#endif

#define CHNL_FLAG_BUSY 0
#define RIFFA_RESET_GRACE_MS 100	// reset, wait, reset again when a transfer was active (as Windows)
#define RIFFA_NAME_REG_OFF 0xF		// FPGA name register: read by the watchdog
#define RIFFA_WATCHDOG_MS 1000		// watchdog period (as Windows)
#define RIFFA_RELOAD_TRIES 20		// reload: bus rescans, 1 s apart, until the reprogrammed FPGA is back
#define CANCEL_REG_OFF 0xF		// written: bit 0 cancels the channel's send, bit 1 its recv
#define CAPS_REG_OFF 0x0		// read (channel 0), only if the INFO register announces it
#define RIFFA_INFO_HAS_CAPS 0x80000000	// INFO register: the FPGA has a capability register
#define RIFFA_CAP_CANCEL 0x1		// capability: per-channel transfer cancel
#define RIFFA_CANCEL_WAIT_MS 100	// wait for a cancelled transfer to end, then reset the FPGA

// User memory of one transfer (send buffer, or the region of one recv
// transaction), pinned and mapped as a whole until the transfer is over.
struct sg_mapping {
	struct page ** pages;
	unsigned long num_pages;
	struct sg_table sgt;		// one entry per page
	int nents;			// entries after dma_map_sg (an IOMMU may merge)
	enum dma_data_direction direction;
	struct scatterlist * cur;	// next mapped entry to give to the FPGA
	int cur_idx;
};

// Events of one channel direction recorded by the interrupt handler (chnl_dir.ev)
#define EV_SG_BUF_READ	0x1	// the FPGA read the scatter gather list
#define EV_TXN_DONE	0x2	// transaction done, words in done_len
#define EV_TXN		0x4	// recv only: new transaction announced, in txn_offlast/txn_len
#define EV_TXN_LEN	0x8	// recv only: EVENT_TXN_OFFLAST handed out, EVENT_TXN_LEN next
#define EV_TXN_DONE_LATER 0x10	// recv only: done of the announced transaction (after EV_TXN)

struct chnl_dir {
	unsigned long flags;		// CHNL_FLAG_BUSY, atomic bit operations only
	wait_queue_head_t waitq;
	spinlock_t lock;		// protects the fields below (taken in the interrupt handler)
	int active;			// a send/recv owns this direction
	unsigned int ev;		// pending EV_* events
	unsigned int done_len;		// TNFR_LEN read at the done
	unsigned int done_later_len;	// recv: TNFR_LEN of EV_TXN_DONE_LATER
	unsigned int txn_offlast;	// recv: announced transaction
	unsigned int txn_len;
	void * buf_addr;
	dma_addr_t buf_hw_addr;
	struct sg_mapping * map;	// mapping of the current transfer/transaction
};

struct fpga_state {
	struct pci_dev * dev;
	unsigned long long irq;
	void __iomem *bar0;
	unsigned long long bar0_addr;
	unsigned long long bar0_len;
	unsigned long long bar0_flags;  
	atomic_t reset_gen;		// incremented by every reset; transfers of an older generation abort
	struct mutex reset_mutex;	// serializes resets
	int resetting;			// a reset is running or the system sleeps: no channel register writes
	int suspended;			// system sleep (suspend / hibernate) until resume (under reset_mutex)
	void * spill_buf_addr;
	dma_addr_t spill_buf_hw_addr;
	int num_sg;
	int sg_buf_size;
	int id;
	char name[16];
	int vendor_id;
	int device_id;
	int num_chnls;
	struct chnl_dir ** recv;
	struct chnl_dir ** send;
	struct mutex lock;
	struct file* lockedFile;
	u16 saved_devctl;		// PCIe settings before probe, restored on remove
	u16 saved_devctl2;
	u16 saved_lnkctl;
	struct kref ref;		// the struct is freed when the last reference goes
	struct rw_semaphore io_sem;	// held for reading by every ioctl; remove takes it for writing
	int present;			// 0 once the device is removed or gone: no register access, new I/O fails
	struct work_struct gone_work;	// checks whether the device is still there (see gone_check)
	struct delayed_work watchdog;	// periodic NAME read, as the Windows driver
	int reload_requested;		// the lock owner asked for a reload at its close (under lock)
	unsigned int caps;		// capability register of the FPGA (0 if it has none)
	int has_cancel;			// transfers are cancelled one by one (caps, or the cancel parameter)
};

struct file_state {
	atomic_t fpga_id;
};

// Global variables (to this file only)
static struct class * mymodule_class;
static dev_t devt;
static atomic_t used_fpgas[NUM_FPGAS];
static struct fpga_state * fpgas[NUM_FPGAS];
static DEFINE_MUTEX(fpgas_mutex);	// protects used_fpgas/fpgas against remove
static struct workqueue_struct * riffa_wq;	// device reloads (drained before the module unloads)

// Cancel of single transfers (timeout or killed process in the middle of one):
// auto = if the FPGA announces it, on / off = forced. Without it the FPGA is reset.
static char * cancel = "auto";
module_param(cancel, charp, 0444);
MODULE_PARM_DESC(cancel, "per-channel transfer cancel: auto (default), on, off");
static unsigned int cancel_wait_ms = RIFFA_CANCEL_WAIT_MS;
module_param(cancel_wait_ms, uint, 0644);
MODULE_PARM_DESC(cancel_wait_ms, "time to wait for a cancelled transfer to end, in ms");

///////////////////////////////////////////////////////
// MEMORY ALLOCATION & HELPER FUNCTIONS
///////////////////////////////////////////////////////

/*
 * Returns the value at the specified address.
 */
static inline unsigned int read_reg(struct fpga_state * sc, int offset)
{
	return readl(sc->bar0 + (offset<<2));
}

/*
 * Writes the value to the specified address.
 */
static inline void write_reg(struct fpga_state * sc, int offset, unsigned int val)
{
	writel(val, sc->bar0 + (offset<<2));
}

#ifdef BUILD_32
/*
 * Needed for 32 bit OS because dma_map_sg macro eventually does some 64 bit
 * division.
 */
unsigned long long __udivdi3(unsigned long long num, unsigned long long den)
{
	do_div(num, den);
	return num;
}
#endif


// These are not defined in the 2.x.y kernels, so just define them
#if LINUX_VERSION_CODE <= KERNEL_VERSION(2,6,39)
#define PCI_EXP_DEVCTL2_IDO_REQ_EN 0x100
#define PCI_EXP_DEVCTL2_IDO_CMP_EN 0x200
#else
/*
 * These are badly named in pre-3.6.11 kernel versions.  We COULD do the same
 * check as above, however (annoyingly) linux for tegra (based on post-3.6.11)
 * picked up the header file from some pre-3.6.11 version, so we'll just make
 * our code ugly and handle the check here:
 */ 
#ifndef PCI_EXP_DEVCTL2_IDO_REQ_EN
#define PCI_EXP_DEVCTL2_IDO_REQ_EN PCI_EXP_IDO_REQ_EN
#endif
#ifndef PCI_EXP_DEVCTL2_IDO_CMP_EN
#define PCI_EXP_DEVCTL2_IDO_CMP_EN PCI_EXP_IDO_CMP_EN
#endif
#endif

#if LINUX_VERSION_CODE <= KERNEL_VERSION(3,6,11)
/*
 * Code used to set ETB and RCB, but not available before 3.0, or incorrectly
 * defined before 3.7. As it is peppered throughout the clean up code, it's just
 * easier to copy the declarations (not verbatim) here than a bunch of conditionals
 * everywhere else.
 */

int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val)
{
	int ret;

	*val = 0;
	if (pos & 1)
		return -EINVAL;

	ret = pci_read_config_word(dev, pci_pcie_cap(dev) + pos, val);
	/*
	 * Reset *val to 0 if pci_read_config_word() fails, it may
	 * have been written as 0xFFFF if hardware error happens
	 * during pci_read_config_word().
	 */
	if (ret)
		*val = 0;
	return ret;
}

int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val)
{
	int ret;

	*val = 0;
	if (pos & 3)
		return -EINVAL;

	ret = pci_read_config_dword(dev, pci_pcie_cap(dev) + pos, val);
	/*
	 * Reset *val to 0 if pci_read_config_dword() fails, it may
	 * have been written as 0xFFFFFFFF if hardware error happens
	 * during pci_read_config_dword().
	 */
	if (ret)
		*val = 0;
	return ret;

}

int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val)
{
	if (pos & 1)
		return -EINVAL;

	return pci_write_config_word(dev, pci_pcie_cap(dev) + pos, val);
}

int pcie_capability_write_dword(struct pci_dev *dev, int pos, u32 val)
{
	if (pos & 3)
		return -EINVAL;

	return pci_write_config_dword(dev, pci_pcie_cap(dev) + pos, val);
}
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	#define pci_alloc_consistent(d, s, a)     dma_alloc_coherent(&(d)->dev, s, a, GFP_ATOMIC)
	#define pci_free_consistent(d, s, a, b)   dma_free_coherent(&(d)->dev, s, a, b)
	#define pci_set_dma_mask(d, m)            dma_set_mask(&(d)->dev, m)
	#define pci_set_consistent_dma_mask(d, m) dma_set_coherent_mask(&(d)->dev, m)
#endif



///////////////////////////////////////////////////////
// INTERRUPT HANDLER
///////////////////////////////////////////////////////

/*
 * Records an event from the interrupt handler (lock held by the caller). Events
 * of a direction that has no transfer are stale (late events of a transfer that
 * already returned) and dropped, except what a recv needs before it starts: the
 * FPGA announces a transaction (and completes a zero-length one) before the
 * application calls recv.
 */
static inline void record_event(struct fpga_state * sc, int chnl, int is_recv,
				struct chnl_dir * d, unsigned int ev)
{
	if (!d->active && !(is_recv && ev == EV_TXN)) {
		DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, stale %s event %x dropped\n",
			sc->id, chnl, is_recv ? "recv" : "send", ev);
		return;
	}
	if (ev == EV_TXN && (d->ev & (EV_TXN | EV_TXN_LEN)))
		pr_err_ratelimited("fpga:%d chnl:%d, recv txn announced before the previous one was read, previous dropped\n",
			sc->id, chnl);
	d->ev |= ev;
}

/*
 * Records a done (lock held by the caller). A recv done that arrives while an
 * announced transaction is still unread belongs to that transaction: it is
 * handed out after it (the FPGA completes zero-length transactions by itself).
 */
static inline void record_done(struct fpga_state * sc, int chnl, int is_recv,
				struct chnl_dir * d, unsigned int len)
{
	if (is_recv && (d->ev & (EV_TXN | EV_TXN_LEN))) {
		d->done_later_len = len;
		d->ev |= EV_TXN_DONE_LATER;
		return;
	}
	d->done_len = len;
	record_event(sc, chnl, is_recv, d, EV_TXN_DONE);
}

/*
 * Hands out the next pending event of a direction, in the order the hardware
 * produces them within one interrupt (SG read, done, new transaction; a recv
 * transaction as EVENT_TXN_OFFLAST then EVENT_TXN_LEN, then its done if it
 * already arrived). Returns 0 and sets type and val, or 1 if no event is
 * pending. An SG read pending with the done of its transfer is dropped: the
 * transfer is over, no list may be written after its done (as Windows).
 */
static inline int pop_event(struct chnl_dir * d, unsigned int * type, unsigned int * val)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&d->lock, flags);
	if ((d->ev & (EV_SG_BUF_READ | EV_TXN_DONE)) == (EV_SG_BUF_READ | EV_TXN_DONE))
		d->ev &= ~EV_SG_BUF_READ;
	if (d->ev & EV_SG_BUF_READ) {
		d->ev &= ~EV_SG_BUF_READ;
		*type = EVENT_SG_BUF_READ;
		*val = 0;
	} else if (d->ev & EV_TXN_DONE) {
		d->ev &= ~EV_TXN_DONE;
		*type = EVENT_TXN_DONE;
		*val = d->done_len;
	} else if (d->ev & EV_TXN) {
		d->ev = (d->ev & ~EV_TXN) | EV_TXN_LEN;
		*type = EVENT_TXN_OFFLAST;
		*val = d->txn_offlast;
	} else if (d->ev & EV_TXN_LEN) {
		d->ev &= ~EV_TXN_LEN;
		*type = EVENT_TXN_LEN;
		*val = d->txn_len;
	} else if (d->ev & EV_TXN_DONE_LATER) {
		d->ev &= ~EV_TXN_DONE_LATER;
		*type = EVENT_TXN_DONE;
		*val = d->done_later_len;
	} else {
		ret = 1;
	}
	spin_unlock_irqrestore(&d->lock, flags);
	return ret;
}

/*
 * Marks a direction owned (active = 1) or released (active = 0) by a send/recv.
 * On release, the pending SG read / done events of its transfer are dropped (an
 * announced recv transaction and its done are kept for the next recv).
 */
static inline void set_active(struct chnl_dir * d, int active)
{
	unsigned long flags;

	spin_lock_irqsave(&d->lock, flags);
	d->active = active;
	if (!active)
		d->ev &= ~(EV_SG_BUF_READ | EV_TXN_DONE);
	spin_unlock_irqrestore(&d->lock, flags);
}

/*
 * Drops every pending event of a direction.
 */
static inline void clear_events(struct chnl_dir * d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->lock, flags);
	d->ev = 0;
	spin_unlock_irqrestore(&d->lock, flags);
}

/*
 * Reads the interrupt vector and processes it. If processing VECT0, off will
 * be 0. If processing VECT1, off will be 6.
 */
static inline void process_intr_vector(struct fpga_state * sc, int off, 
				unsigned int vect)
{
	// VECT_0/VECT_1 are organized from right to left (LSB to MSB) as:
	// [ 0] TX_TXN			for channel 0 in VECT_0, channel 6 in VECT_1
	// [ 1] TX_SG_BUF_RECVD	for channel 0 in VECT_0, channel 6 in VECT_1
	// [ 2] TX_TXN_DONE		for channel 0 in VECT_0, channel 6 in VECT_1
	// [ 3] RX_SG_BUF_RECVD	for channel 0 in VECT_0, channel 6 in VECT_1
	// [ 4] RX_TXN_DONE		for channel 0 in VECT_0, channel 6 in VECT_1
	// ...
	// [25] TX_TXN			for channel 5 in VECT_0, channel 11 in VECT_1
	// [26] TX_SG_BUF_RECVD	for channel 5 in VECT_0, channel 11 in VECT_1
	// [27] TX_TXN_DONE		for channel 5 in VECT_0, channel 11 in VECT_1
	// [28] RX_SG_BUF_RECVD	for channel 5 in VECT_0, channel 11 in VECT_1
	// [29] RX_TXN_DONE		for channel 5 in VECT_0, channel 11 in VECT_1
	// Positions 30 - 31 in both VECT_0 and VECT_1 are zero.

	unsigned int offlast;
	unsigned int len;
	int recv;
	int send;
	int chnl;
	int i;

//pr_info("intrpt_handler received:%08x\n", vect);
	if (vect & 0xC0000000) {
		pr_err("fpga:%d, received bad interrupt vector:%08x\n", sc->id, vect);
		return;
	}

	for (i = 0; i < 6 && (i+off) < sc->num_chnls; ++i) {
		chnl = i + off;
		recv = 0; 
		send = 0; 

		// TX (PC receive) scatter gather buffer is read.
		if (vect & (1<<((5*i)+1))) { 
			recv = 1; 
			// Keep track so the thread can handle this.
			spin_lock(&sc->recv[chnl]->lock);
			record_event(sc, chnl, 1, sc->recv[chnl], EV_SG_BUF_READ);
			spin_unlock(&sc->recv[chnl]->lock);
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, recv sg buf read\n", sc->id, chnl);
		}

		// TX (PC receive) transaction done.
		if (vect & (1<<((5*i)+2))) { 
			recv = 1; 
			// Read the transferred amount.
			len = read_reg(sc, CHNL_REG(chnl, TX_TNFR_LEN_REG_OFF));
			// Notify the thread.
			spin_lock(&sc->recv[chnl]->lock);
			record_done(sc, chnl, 1, sc->recv[chnl], len);
			spin_unlock(&sc->recv[chnl]->lock);
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, recv txn done\n", sc->id, chnl);
		}

		// New TX (PC receive) transaction.
		if (vect & (1<<((5*i)+0))) { 
			recv = 1; 
			// Read the offset/last and length, with the channel lock held:
			// reading the length makes this transaction the one a cancel
			// ends, and the cancel of the previous one must not be written
			// after that (see chnl_cancel)
			spin_lock(&sc->recv[chnl]->lock);
			offlast = read_reg(sc, CHNL_REG(chnl, TX_OFFLAST_REG_OFF));
			len = read_reg(sc, CHNL_REG(chnl, TX_LEN_REG_OFF));
			// Keep track of this transaction
			sc->recv[chnl]->txn_offlast = offlast;
			sc->recv[chnl]->txn_len = len;
			record_event(sc, chnl, 1, sc->recv[chnl], EV_TXN);
			spin_unlock(&sc->recv[chnl]->lock);
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, recv txn (len:%d off:%d last:%d)\n", sc->id, chnl, len, (offlast>>1), (offlast & 0x1));
		}

		// RX (PC send) scatter gather buffer is read.
		if (vect & (1<<((5*i)+3))) { 
			send = 1; 
			// Keep track so the thread can handle this.
			spin_lock(&sc->send[chnl]->lock);
			record_event(sc, chnl, 0, sc->send[chnl], EV_SG_BUF_READ);
			spin_unlock(&sc->send[chnl]->lock);
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, send sg buf read\n", sc->id, chnl);
		}

		// RX (PC send) transaction done.
		if (vect & (1<<((5*i)+4))) {
			send = 1; 
			// Read the transferred amount.
			len = read_reg(sc, CHNL_REG(chnl, RX_TNFR_LEN_REG_OFF));
			// Notify the thread.
			spin_lock(&sc->send[chnl]->lock);
			record_done(sc, chnl, 0, sc->send[chnl], len);
			spin_unlock(&sc->send[chnl]->lock);
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, send txn done\n", sc->id, chnl);
		}

		// Wake up the thread?
		if (recv)
			wake_up(&sc->recv[chnl]->waitq);
		if (send)
			wake_up(&sc->send[chnl]->waitq);
	}
}

/*
 * Interrupt handler for all interrupts on all files. Reads data/values
 * from FPGA and wakes up waiting threads to process the data. Always returns
 * IRQ_HANDLED.
 */
static irqreturn_t intrpt_handler(int irq, void *dev_id) 
{
	unsigned int vect0;
	unsigned int vect1;
	struct fpga_state * sc;

	sc = (struct fpga_state *)dev_id;
	vect0 = 0;
	vect1 = 0;

	if (sc == NULL) {
		pr_err("invalid fpga_state pointer\n");
		return IRQ_HANDLED;
	}

	{
		// Read the interrupt vector(s) (a reset keeps this handler out with disable_irq):
		vect0 = read_reg(sc, IRQ_REG0_OFF);
		if (sc->num_chnls > 6)
			vect1 = read_reg(sc, IRQ_REG1_OFF);
		// All-ones: the device is gone (or inside a reset); nothing to
		// process. Whether it is gone is checked outside interrupt context.
		if (vect0 == 0xFFFFFFFF || vect1 == 0xFFFFFFFF) {
			if (READ_ONCE(sc->present))
				schedule_work(&sc->gone_work);
			return IRQ_HANDLED;
		}

		// Process the vector(s)
		process_intr_vector(sc, 0, vect0);
		if (sc->num_chnls > 6)
			process_intr_vector(sc, 6, vect1);
	}

	return IRQ_HANDLED;
}


///////////////////////////////////////////////////////
// FILE OPERATION HANDLERS
///////////////////////////////////////////////////////

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 12, 0)
#define kvmalloc_array(n, size, flags) kcalloc(n, size, flags)
#endif

/*
 * Releases a mapping made by map_user_region: unmaps it, then unpins the pages
 * (marked dirty when the FPGA wrote them). Only call it when the FPGA can no
 * longer access the memory (transfer done, or the FPGA reset), or by policy on a
 * timeout (as Windows, until the per-stream cancel).
 */
static void unmap_user_region(struct fpga_state * sc, struct sg_mapping * map)
{
	unsigned long i;
	int dirty;

	if (map == NULL)
		return;
	dirty = (map->direction == DMA_FROM_DEVICE);
	if (map->nents > 0)
		dma_unmap_sg(&sc->dev->dev, map->sgt.sgl, map->sgt.orig_nents, map->direction);
	sg_free_table(&map->sgt);
	#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
	unpin_user_pages_dirty_lock(map->pages, map->num_pages, dirty);
	#else
	for (i = 0; i < map->num_pages; ++i) {
		if (dirty)
			set_page_dirty_lock(map->pages[i]);
		put_page(map->pages[i]);
	}
	#endif
	(void)i;
	kvfree(map->pages);
	kfree(map);
}

/*
 * Pins and maps length bytes of user memory at udata (32 bit word aligned), all
 * of it or nothing, for a DMA in the given direction (only pages the FPGA writes
 * are pinned writable). Returns the mapping or an ERR_PTR. Nothing is given to
 * the FPGA here: fill_sg_list hands the mapping out list by list.
 */
static struct sg_mapping * map_user_region(struct fpga_state * sc, int chnl,
				unsigned long udata, unsigned long long length,
				enum dma_data_direction direction)
{
	const char * dir = (direction == DMA_TO_DEVICE ? "send" : "recv");
	unsigned int gup = (direction == DMA_FROM_DEVICE ? FOLL_WRITE : 0);
	struct sg_mapping * map;
	struct scatterlist * sg;
	unsigned long num_pages;
	unsigned long long len_rem = length;
	unsigned int fp_offset;
	unsigned int len;
	long pinned;
	unsigned long i;
	int err;

	num_pages = ((udata + length - 1)>>PAGE_SHIFT) - (udata>>PAGE_SHIFT) + 1;
	if (num_pages > INT_MAX)
		return ERR_PTR(-EINVAL);
	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (map == NULL)
		return ERR_PTR(-ENOMEM);
	map->direction = direction;
	map->pages = kvmalloc_array(num_pages, sizeof(*map->pages), GFP_KERNEL);
	if (map->pages == NULL) {
		err = -ENOMEM;
		goto err_free;
	}

	// Pin the user pages
	#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
	pinned = pin_user_pages_fast(udata & PAGE_MASK, (int)num_pages, gup, map->pages);
	#else
	pinned = get_user_pages_fast(udata & PAGE_MASK, (int)num_pages, gup, map->pages);
	#endif
	if (pinned < 0 || (unsigned long)pinned < num_pages) {
		pr_err("fpga:%d chnl:%d, %s unable to pin the user buffer (%ld of %lu pages)\n",
			sc->id, chnl, dir, pinned, num_pages);
		map->num_pages = (pinned > 0 ? pinned : 0);
		err = -EFAULT;
		goto err_unpin;
	}
	map->num_pages = num_pages;

	// One scatterlist entry per page
	if (sg_alloc_table(&map->sgt, num_pages, GFP_KERNEL)) {
		err = -ENOMEM;
		goto err_unpin;
	}
	fp_offset = (udata & (~PAGE_MASK));
	for_each_sg(map->sgt.sgl, sg, map->sgt.orig_nents, i) {
		len = ((fp_offset + len_rem) > PAGE_SIZE ? (PAGE_SIZE - fp_offset) : len_rem);
		sg_set_page(sg, map->pages[i], len, fp_offset);
		len_rem -= len;
		fp_offset = 0;
	}

	map->nents = dma_map_sg(&sc->dev->dev, map->sgt.sgl, map->sgt.orig_nents, direction);
	if (map->nents <= 0) {
		pr_err("fpga:%d chnl:%d, %s unable to map the user buffer\n", sc->id, chnl, dir);
		map->nents = 0;
		sg_free_table(&map->sgt);
		err = -ENOMEM;
		goto err_unpin;
	}
	map->cur = map->sgt.sgl;
	map->cur_idx = 0;
	return map;

err_unpin:
	#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
	unpin_user_pages(map->pages, map->num_pages);
	#else
	for (i = 0; i < map->num_pages; ++i)
		put_page(map->pages[i]);
	#endif
	kvfree(map->pages);
err_free:
	kfree(map);
	return ERR_PTR(err);
}

/*
 * Writes the next scatter gather list for the FPGA into sg_buf: up to num_sg
 * elements of the mapping (if any) from where the previous list stopped, then,
 * once the mapping is all given out, elements of the spill buffer for the
 * *overflow_rem bytes that do not fit the user buffer. Returns the number of
 * elements; *user_bytes is set to the user memory they cover.
 */
static int fill_sg_list(struct fpga_state * sc, void * sg_buf, struct sg_mapping * map,
				unsigned long long * overflow_rem, unsigned long long * user_bytes)
{
	unsigned int * sg_buf_ptr = (unsigned int *)sg_buf;
	dma_addr_t hw_addr;
	unsigned int hw_len;
	int num_sg = 0;

	*user_bytes = 0;
	while (map != NULL && map->cur_idx < map->nents && num_sg < sc->num_sg) {
		hw_addr = sg_dma_address(map->cur);
		hw_len = sg_dma_len(map->cur);
		// Layout the FPGA handles on every build (HDL B17, riffa_comm.md 6.1):
		// only the first element may start off 8 byte alignment, and only the
		// first and last may have an odd number of words
		WARN_ON_ONCE(map->cur_idx > 0 && (hw_addr & 7));
		WARN_ON_ONCE(map->cur_idx > 0 && map->cur_idx < map->nents - 1 && (hw_len & 7));
		sg_buf_ptr[(num_sg*4)+0] = (hw_addr & 0xFFFFFFFF);
		sg_buf_ptr[(num_sg*4)+1] = ((hw_addr>>32) & 0xFFFFFFFF);
		sg_buf_ptr[(num_sg*4)+2] = hw_len>>2; // Words!
		*user_bytes += hw_len;
		num_sg++;
		map->cur = sg_next(map->cur);
		map->cur_idx++;
	}

	// Provide scatter gather mappings for overflow data (all in spill common buffer)
	while ((map == NULL || map->cur_idx >= map->nents) && *overflow_rem > 0 && num_sg < sc->num_sg) {
		sg_buf_ptr[(num_sg*4)+0] = (sc->spill_buf_hw_addr & 0xFFFFFFFF);
		sg_buf_ptr[(num_sg*4)+1] = ((sc->spill_buf_hw_addr>>32) & 0xFFFFFFFF);
		sg_buf_ptr[(num_sg*4)+2] = SPILL_BUF_SIZE>>2; // Words!
		num_sg++;
		*overflow_rem -= (SPILL_BUF_SIZE > *overflow_rem ? *overflow_rem : SPILL_BUF_SIZE);
	}
	return num_sg;
}

/*
 * Converts a timeout in ms (0 = wait forever) to jiffies for schedule_timeout.
 * Rounds up, plus one jiffy: the next tick may come at any time, so a wait of
 * N jiffies only guarantees N-1 full ones. The wait lasts at least timeout ms.
 */
static inline long timeout_to_jiffies(unsigned long long timeout)
{
	if (timeout == 0)
		return MAX_SCHEDULE_TIMEOUT;
	return (long)msecs_to_jiffies(timeout > UINT_MAX - 1 ? UINT_MAX - 1 : (unsigned int)timeout) + 1;
}

static void reset_fpga(struct fpga_state * sc);

/*
 * True when the transfer that started in generation gen must end: a reset
 * happened, or the device was removed or is gone.
 */
static inline int transfer_ended(struct fpga_state * sc, int gen)
{
	return atomic_read(&sc->reset_gen) != gen || !READ_ONCE(sc->present);
}

/*
 * Register writes of a transfer happen under its channel-direction lock, only
 * while no reset is running and the transfer's generation is current (a reset
 * makes the FPGA forget the transfer; writing after it would start a new one,
 * and writing during the INFO read is lost). Returns 0 if written, -1 if the
 * transfer was aborted by a reset (the caller returns as aborted).
 */
static inline int write_sg_regs(struct fpga_state * sc, int chnl, int is_recv,
				int gen, int num_sg)
{
	struct chnl_dir * d = is_recv ? sc->recv[chnl] : sc->send[chnl];
	unsigned long flags;

	spin_lock_irqsave(&d->lock, flags);
	if (READ_ONCE(sc->resetting) || transfer_ended(sc, gen)) {
		spin_unlock_irqrestore(&d->lock, flags);
		return -1;
	}
	if (is_recv) {
		write_reg(sc, CHNL_REG(chnl, TX_SG_ADDR_LO_REG_OFF), (d->buf_hw_addr & 0xFFFFFFFF));
		write_reg(sc, CHNL_REG(chnl, TX_SG_ADDR_HI_REG_OFF), ((d->buf_hw_addr>>32) & 0xFFFFFFFF));
		write_reg(sc, CHNL_REG(chnl, TX_SG_LEN_REG_OFF), 4 * num_sg);
	} else {
		write_reg(sc, CHNL_REG(chnl, RX_SG_ADDR_LO_REG_OFF), (d->buf_hw_addr & 0xFFFFFFFF));
		write_reg(sc, CHNL_REG(chnl, RX_SG_ADDR_HI_REG_OFF), ((d->buf_hw_addr>>32) & 0xFFFFFFFF));
		write_reg(sc, CHNL_REG(chnl, RX_SG_LEN_REG_OFF), 4 * num_sg);
	}
	spin_unlock_irqrestore(&d->lock, flags);
	return 0;
}

/*
 * Announces a send (offset/last, then length) under the same rules as
 * write_sg_regs. Returns 0 if written, -1 if aborted by a reset.
 */
static inline int write_send_start(struct fpga_state * sc, int chnl, int gen,
				unsigned int offset, unsigned int last, unsigned int len)
{
	struct chnl_dir * d = sc->send[chnl];
	unsigned long flags;

	spin_lock_irqsave(&d->lock, flags);
	if (READ_ONCE(sc->resetting) || transfer_ended(sc, gen)) {
		spin_unlock_irqrestore(&d->lock, flags);
		return -1;
	}
	write_reg(sc, CHNL_REG(chnl, RX_OFFLAST_REG_OFF), ((offset<<1) | last));
	write_reg(sc, CHNL_REG(chnl, RX_LEN_REG_OFF), len);
	spin_unlock_irqrestore(&d->lock, flags);
	return 0;
}

/*
 * Ends the transfer of a channel direction that the FPGA may still be moving:
 * tells the FPGA to cancel it and waits for its done. Until then the FPGA can
 * access the user buffer, so the wait is not interruptible (the caller may be a
 * dying process) and the caller releases the buffer only afterwards.
 * Returns 0 and the words moved if the transfer ended (cancelled, or completed
 * meanwhile), 1 if a reset or the removal of the device ended it, -1 if the
 * FPGA has no cancel or did not answer: the caller must reset the FPGA.
 */
static int chnl_cancel(struct fpga_state * sc, int chnl, int is_recv, int gen,
				unsigned int * words)
{
	struct chnl_dir * d = is_recv ? sc->recv[chnl] : sc->send[chnl];
	unsigned long flags;
	int ret = -1;

	*words = 0;
	spin_lock_irqsave(&d->lock, flags);
	d->ev &= ~EV_SG_BUF_READ;	// no more lists for this transfer
	if (transfer_ended(sc, gen)) {
		spin_unlock_irqrestore(&d->lock, flags);
		return 1;
	}
	if (READ_ONCE(sc->resetting)) {
		// A reset is running: it ends this transfer and wakes this queue
		spin_unlock_irqrestore(&d->lock, flags);
		wait_event(d->waitq, transfer_ended(sc, gen));
		return 1;
	}
	if (is_recv && !(d->ev & EV_TXN_DONE) && (d->ev & (EV_TXN | EV_TXN_LEN))) {
		// A later transaction was already announced: this one is over
		spin_unlock_irqrestore(&d->lock, flags);
		return 0;
	}
	if (!(d->ev & EV_TXN_DONE)) {
		if (!sc->has_cancel) {
			spin_unlock_irqrestore(&d->lock, flags);
			return -1;
		}
		// Under the lock: the interrupt handler cannot acknowledge the next
		// receive transaction between the check above and this write (the
		// cancel would end that one instead)
		write_reg(sc, CHNL_REG(chnl, CANCEL_REG_OFF), is_recv ? 2 : 1);
	}
	spin_unlock_irqrestore(&d->lock, flags);

	wait_event_timeout(d->waitq, (READ_ONCE(d->ev) & EV_TXN_DONE) || transfer_ended(sc, gen),
		msecs_to_jiffies(cancel_wait_ms) + 1);

	spin_lock_irqsave(&d->lock, flags);
	d->ev &= ~EV_SG_BUF_READ;
	if (d->ev & EV_TXN_DONE) {
		d->ev &= ~EV_TXN_DONE;
		*words = d->done_len;
		ret = 0;
	} else if (transfer_ended(sc, gen)) {
		ret = 1;
	}
	spin_unlock_irqrestore(&d->lock, flags);
	if (ret == -1)
		pr_err("fpga:%d chnl:%d, %s cancel not answered, resetting\n", sc->id, chnl, is_recv ? "recv" : "send");
	return ret;
}

/*
 * Stops a transfer the FPGA may still be moving, before its memory is
 * released: cancels it, or resets the FPGA if that is not possible (the reset
 * applies the grace period, as this transfer is active). Returns 1 and the
 * words the FPGA moved if it was cancelled, 0 if a reset ended it.
 */
static int stop_transfer(struct fpga_state * sc, int chnl, int is_recv, int gen,
				unsigned int * words)
{
	int ret = chnl_cancel(sc, chnl, is_recv, gen, words);

	if (ret == -1)
		reset_fpga(sc);
	return ret == 0;
}

/*
 * Reads data from the FPGA. Will block until all the data is received from the
 * FPGA unless timeout is non-zero. If timeout is non-zero, the function will 
 * block until all the data is received or until the timeout expires. Received 
 * data will be written directly into the user buffer, bufp, by the DMA process
 * (using scatter gather). Up to len words (each word == 32 bits) will be 
 * written. On success, the number of words received are returned. On error, 
 * returns a negative value. 
 */
static inline long chnl_recv(struct fpga_state * sc, int chnl,
				char  __user * bufp, unsigned int len, unsigned long long timeout)
{
	struct chnl_dir * d = sc->recv[chnl];
	struct sg_mapping * map;
	long tymeouto;
	long tymeout;
	int dma_active = 0;	// an SG list was given to the FPGA and no done came yet
	int nomsg;
	int num_sg;
	long err = 0;
	unsigned int msg_type;
	unsigned int msg;
	unsigned int cwords;	// words of a cancelled transaction
	int last = -1;
	unsigned long long offset = 0;
	unsigned long long length = 0;
	unsigned long long overflow = 0;
	unsigned long long capacity = (((unsigned long long)len)<<2);
	unsigned long long recvd = 0;		// words of the current transaction (bytes)
	unsigned long long total = 0;		// bytes of the completed transactions of this call
	unsigned long long bytes;
	unsigned long long prev_bytes = 0;	// user bytes of the list before the current one
	unsigned long long cur_bytes = 0;	// user bytes of the current list
	const unsigned long ubase = (unsigned long)bufp;	// every transaction's offset is from here
	unsigned long udata = ubase;
	unsigned long max_ptr;

	int gen = atomic_read(&sc->reset_gen);	// a reset ends this transfer

	DEFINE_WAIT(wait);

	// Convert timeout to jiffies.
	tymeout = timeout_to_jiffies(timeout);
	tymeouto = tymeout;

	d->map = NULL;

	// Continue until we get a message or timeout.
	while (1) {
		while ((nomsg = pop_event(d, &msg_type, &msg))) {
			prepare_to_wait(&d->waitq, &wait, TASK_KILLABLE);
			// Another check before we schedule.
			if ((nomsg = pop_event(d, &msg_type, &msg)) &&
					!transfer_ended(sc, gen))
				tymeout = schedule_timeout(tymeout);
			finish_wait(&d->waitq, &wait);
			if (transfer_ended(sc, gen)) {
				// The reset stopped the FPGA (after the grace period), or the
				// device is gone: safe to release
				pr_info("fpga:%d chnl:%d, recv aborted by a reset or device removal\n", sc->id, chnl);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -100 - (long)((total + recvd)>>2);
			}
			if (fatal_signal_pending(current)) {
				// Killed (only fatal signals end a transfer): a transfer the
				// FPGA may still be moving is cancelled before its memory is
				// released (not if its done was just taken: it is over)
				if (dma_active && !(!nomsg && msg_type == EVENT_TXN_DONE))
					stop_transfer(sc, chnl, 1, gen, &cwords);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -EINTR;
			}
			if (!nomsg)
				break;
			if (tymeout == 0) {
				pr_err("fpga:%d chnl:%d, recv timed out\n", sc->id, chnl);
				schedule_work(&sc->gone_work);	// a vanished device also looks like this
				// The FPGA may still be writing the buffer: cancel the
				// transaction first; its done tells the words written
				if (dma_active && stop_transfer(sc, chnl, 1, gen, &cwords))
					recvd = (((unsigned long long)cwords)<<2);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -100 - (long)((total + recvd)>>2);
			}
		}
		tymeout = tymeouto;

		// Process the message.
		switch (msg_type) {
		case EVENT_TXN_OFFLAST:
			// Read the offset and last flags (always before reading length)
			offset = (((unsigned long long)(msg>>1))<<2);
			last = (msg & 0x1);
			break;

		case EVENT_TXN_LEN:
			// Read the length
			length = (((unsigned long long)msg)<<2);
			recvd = 0;
			overflow = 0;
			prev_bytes = 0;
			cur_bytes = 0;
			// Check for address overflow
			max_ptr = (unsigned long)(ubase + offset + length - 1);
			if (max_ptr < ubase) {
				pr_err("fpga:%d chnl:%d, recv pointer address overflow\n", sc->id, chnl);
				overflow = length;
				length = 0;
			}
			// Check for capacity overflow
			if ((offset + length) > capacity) {
				if (offset > capacity) {
					overflow = length;
					length = 0;
				}
				else {
					overflow = length + offset - capacity;
					length = capacity - offset;
				}
			}
			// Use the recv common buffer to share the scatter gather elements.
			if (length > 0 || overflow > 0) {
				// Offsets are from the start of the buffer for every
				// transaction of the call (as Windows)
				udata = ubase + offset;
				// Pin and map the whole region of this transaction before
				// telling the FPGA anything; kept until the done
				if (length > 0) {
					map = map_user_region(sc, chnl, udata, length, DMA_FROM_DEVICE);
					if (IS_ERR(map)) {
						// The FPGA has the data: let it write all of it
						// to the spill buffer, then report the error
						err = PTR_ERR(map);
						overflow += length;
						length = 0;
						map = NULL;
					}
					d->map = map;
				}
				num_sg = fill_sg_list(sc, d->buf_addr, d->map, &overflow, &bytes);
				// Update based on the list
				udata += bytes;
				length -= bytes;
				cur_bytes = bytes;
				// Let FPGA know about the scatter gather buffer.
				if (write_sg_regs(sc, chnl, 1, gen, num_sg)) {
					unmap_user_region(sc, d->map);
					d->map = NULL;
					return -100 - (long)((total + recvd)>>2);
				}
				dma_active = 1;
				DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, recv sg buf populated, %d sent\n", sc->id, chnl, num_sg);
			}
			break;

		case EVENT_SG_BUF_READ:
			// Ignore if we haven't received offlast/len.
			if (last == -1)
				break;
			// The list before the current one is complete (nothing is
			// released: the FPGA may still be transferring it, B14)
			recvd += prev_bytes;
			prev_bytes = 0;
			// Populate the common buffer with more scatter gather data?
			if (length > 0 || overflow > 0) {
				num_sg = fill_sg_list(sc, d->buf_addr, d->map, &overflow, &bytes);
				// Update based on the list
				udata += bytes;
				length -= bytes;
				prev_bytes = cur_bytes;
				cur_bytes = bytes;
				if (write_sg_regs(sc, chnl, 1, gen, num_sg)) {
					unmap_user_region(sc, d->map);
					d->map = NULL;
					return -100 - (long)((total + recvd)>>2);
				}
				DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, recv sg buf populated, %d sent\n", sc->id, chnl, num_sg);
			}
			break;

		case EVENT_TXN_DONE:
			// Ignore if we haven't received offlast/len.
			if (last == -1)
				break;
			// Update with the true value of words transferred (data spilled
			// beyond the buffer included, as Windows); the call returns the
			// sum over its transactions
			recvd = (((unsigned long long)msg)<<2);
			total += recvd;
			recvd = 0;
			// The transaction is over: release its memory
			unmap_user_region(sc, d->map);
			d->map = NULL;
			dma_active = 0;
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, received %d words\n", sc->id, chnl, (unsigned int)(total>>2));
			// Return if this was the last transaction.
			if (last)
				return err ? err : (long)(total>>2);
			break;

		default: 
			pr_err("fpga:%d chnl:%d, received unknown msg: %08x\n", sc->id, chnl, msg);
			break;
		}
	}

	return 0;
}

static inline long chnl_recv_wrapcheck(struct fpga_state * sc, int chnl,
				char  __user * bufp, unsigned int len, unsigned long long timeout)
{
	unsigned long udata = (unsigned long)bufp;
	long ret;

	// Validate the parameters.
	if (chnl >= sc->num_chnls || chnl < 0) {
		pr_info("fpga:%d chnl:%d, recv channel invalid!\n", sc->id, chnl);
		return -EINVAL;
	}
	if (len == 0) {
		// Nowhere to receive: rejected without touching the channel (as Windows)
		pr_info("fpga:%d chnl:%d, recv with zero capacity\n", sc->id, chnl);
		return -EINVAL;
	}
	if (udata & 0x3) {
		pr_info("fpga:%d chnl:%d, recv user buffer must be 32 bit word aligned!\n", sc->id, chnl);
		return -EINVAL;
	}

	// Ensure no simultaneous operations from several threads
	if (test_and_set_bit(CHNL_FLAG_BUSY, &sc->recv[chnl]->flags) != 0) {
		pr_err("fpga:%d chnl:%d, recv conflict between threads!\n", sc->id, chnl);
		return -EBUSY;
	}
	set_active(sc->recv[chnl], 1);

	ret = chnl_recv(sc, chnl, bufp, len, timeout);

	set_active(sc->recv[chnl], 0);
	// Clear the busy flag
	clear_bit(CHNL_FLAG_BUSY, &sc->recv[chnl]->flags);

	return ret;
}

/*
 * Writes data to the FPGA channel specified. Will block until all the data is 
 * sent to the FPGA unless a non-zero timeout is configured. If timeout is non-
 * zero, then the function will block until all data is sent or when the timeout
 * ms elapses. User data from the bufp pointer will be sent, up to len words
 * (each word == 32 bits). The channel will be told how much data to expect and 
 * at what offset. If last == 1, the FPGA channel will recognize this 
 * transaction as complete after sending. If last == 0, the FPGA channel will 
 * expect additional transactions. On success, returns the number of words sent. 
 * On error, returns a negative value. 
 */
static inline long chnl_send(struct fpga_state * sc, int chnl,
				const char  __user * bufp, unsigned int len, unsigned int offset,
				unsigned int last, unsigned long long timeout)
{
	struct chnl_dir * d = sc->send[chnl];
	struct sg_mapping * map;
	long tymeouto;
	long tymeout;
	int dma_active = 0;	// an SG list was given to the FPGA and no done came yet
	int nomsg;
	int num_sg;
	unsigned int msg_type;
	unsigned int msg;
	unsigned int cwords;	// words of the cancelled send
	unsigned long long sent = 0;
	unsigned long long length = (((unsigned long long)len)<<2);
	unsigned long long overflow = 0;
	unsigned long long bytes;
	unsigned long long prev_bytes = 0;	// bytes of the list before the current one
	unsigned long long cur_bytes = 0;	// bytes of the current list
	unsigned long udata = (unsigned long)bufp;

	int gen = atomic_read(&sc->reset_gen);	// a reset ends this transfer

	DEFINE_WAIT(wait);

	// Convert timeout to jiffies.
	tymeout = timeout_to_jiffies(timeout);
	tymeouto = tymeout;

	// Drop events left from an earlier send (a send announces itself)
	clear_events(d);
	d->map = NULL;

	// Pin and map the whole buffer before telling the FPGA anything: a failure
	// here leaves the FPGA untouched
	if (len > 0) {
		map = map_user_region(sc, chnl, udata, length, DMA_TO_DEVICE);
		if (IS_ERR(map))
			return PTR_ERR(map);
		d->map = map;
	}

	// Let FPGA know about transfer.
	DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, send (len:%d off:%d last:%d)\n", sc->id, chnl, len, offset, last);
	if (write_send_start(sc, chnl, gen, offset, last, len)) {
		unmap_user_region(sc, d->map);
		d->map = NULL;
		return -100;
	}
	if (len == 0)
		return 0;

	// Use the send common buffer to share the scatter gather data
	num_sg = fill_sg_list(sc, d->buf_addr, d->map, &overflow, &bytes);
	length -= bytes;
	cur_bytes = bytes;

	// Let FPGA know about the scatter gather buffer.
	if (write_sg_regs(sc, chnl, 0, gen, num_sg)) {
		unmap_user_region(sc, d->map);
		d->map = NULL;
		return -100;
	}
	dma_active = 1;
	DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, send sg buf populated, %d sent\n", sc->id, chnl, num_sg);

	// Continue until we get a message or timeout.
	while (1) {
		while ((nomsg = pop_event(d, &msg_type, &msg))) {
			prepare_to_wait(&d->waitq, &wait, TASK_KILLABLE);
			// Another check before we schedule.
			if ((nomsg = pop_event(d, &msg_type, &msg)) &&
					!transfer_ended(sc, gen))
				tymeout = schedule_timeout(tymeout);
			finish_wait(&d->waitq, &wait);
			if (transfer_ended(sc, gen)) {
				// The reset stopped the FPGA (after the grace period), or the
				// device is gone: safe to release
				pr_info("fpga:%d chnl:%d, send aborted by a reset or device removal\n", sc->id, chnl);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -100 - (long)(sent>>2);
			}
			if (fatal_signal_pending(current)) {
				// Killed (only fatal signals end a transfer): a transfer the
				// FPGA may still be moving is cancelled before its memory is
				// released (not if its done was just taken: it is over)
				if (dma_active && !(!nomsg && msg_type == EVENT_TXN_DONE))
					stop_transfer(sc, chnl, 0, gen, &cwords);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -EINTR;
			}
			if (!nomsg)
				break;
			if (tymeout == 0) {
				pr_err("fpga:%d chnl:%d, send timed out\n", sc->id, chnl);
				schedule_work(&sc->gone_work);	// a vanished device also looks like this
				// The FPGA may still be reading the buffer: cancel the send
				// first; its done tells the words read
				if (dma_active && stop_transfer(sc, chnl, 0, gen, &cwords))
					sent = (((unsigned long long)cwords)<<2);
				unmap_user_region(sc, d->map);
				d->map = NULL;
				return -100 - (long)(sent>>2);
			}
		}
		tymeout = tymeouto;

		// Process the message.
		switch (msg_type) {
		case EVENT_SG_BUF_READ:
			// The list before the current one is complete (nothing is
			// released: the FPGA may still be reading it, B14)
			sent += prev_bytes;
			prev_bytes = 0;
			// Populate the common buffer with more scatter gather data?
			if (length > 0) {
				num_sg = fill_sg_list(sc, d->buf_addr, d->map, &overflow, &bytes);
				length -= bytes;
				prev_bytes = cur_bytes;
				cur_bytes = bytes;
				if (write_sg_regs(sc, chnl, 0, gen, num_sg)) {
					unmap_user_region(sc, d->map);
					d->map = NULL;
					return -100 - (long)(sent>>2);
				}
				DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, send sg buf populated, %d sent\n", sc->id, chnl, num_sg);
			}
			break;

		case EVENT_TXN_DONE:
			// Update with the true value of words transferred.
			sent = (((unsigned long long)msg)<<2);
			// Return as this is the end of the transaction.
			unmap_user_region(sc, d->map);
			d->map = NULL;
			DEBUG_MSG(KERN_INFO "riffa: fpga:%d chnl:%d, sent %d words\n", sc->id, chnl, (unsigned int)(sent>>2));
			return (long)(sent>>2);

		default: 
			pr_err("fpga:%d chnl:%d, received unknown msg: %08x\n", sc->id, chnl, msg);
			break;
		}
	}

	return 0;
}

static inline long chnl_send_wrapcheck(struct fpga_state * sc, int chnl,
				const char  __user * bufp, unsigned int len, unsigned int offset,
				unsigned int last, unsigned long long timeout)
{
	unsigned long long length = (((unsigned long long)len)<<2);
	unsigned long udata = (unsigned long)bufp;
	unsigned long max_ptr;
	long ret;

	// Validate the parameters.
	if (chnl >= sc->num_chnls || chnl < 0) {
		pr_info("fpga:%d chnl:%d, send channel invalid!\n", sc->id, chnl);
		return -EINVAL;
	}
	if (last > 1) {
		pr_info("fpga:%d chnl:%d, send last must be 0 or 1\n", sc->id, chnl);
		return -EINVAL;
	}
	// The FPGA gets the offset in 31 bits (RX_OFFLAST = offset << 1 | last)
	if (offset > 0x7FFFFFFF) {
		pr_info("fpga:%d chnl:%d, send offset invalid: %u\n", sc->id, chnl, offset);
		return -EINVAL;
	}
	// Nothing to send: done without touching the FPGA (as Windows; before the
	// pointer checks, which assume at least one word)
	if (len == 0)
		return 0;
	max_ptr = (unsigned long)(udata + length - 1);
	if (max_ptr < udata) {
		pr_err("fpga:%d chnl:%d, send pointer address overflow\n", sc->id, chnl);
		return -EINVAL;
	}
	if (udata & 0x3) {
		pr_info("fpga:%d chnl:%d, send user buffer must be 32 bit word aligned!\n", sc->id, chnl);
		return -EINVAL;
	}

	// Ensure no simultaneous operations from several threads
	if (test_and_set_bit(CHNL_FLAG_BUSY, &sc->send[chnl]->flags) != 0) {
		pr_err("fpga:%d chnl:%d, send conflict between threads!\n", sc->id, chnl);
		return -EBUSY;
	}
	set_active(sc->send[chnl], 1);

	ret = chnl_send(sc, chnl, bufp, len, offset, last, timeout);

	set_active(sc->send[chnl], 0);
	// Clear the busy flag
	clear_bit(CHNL_FLAG_BUSY, &sc->send[chnl]->flags);

	return ret;
}

/*
 * Populates the fpga_info struct with the current FPGA state information. On 
 * success, returns 0. On error, returns a negative value. 
 */
static inline int list_fpgas(fpga_info_list * list)
{
	int i;
	int num_fpgas = 0;
	struct fpga_state * sc;

	mutex_lock(&fpgas_mutex);
	for (i = 0; i < NUM_FPGAS; ++i) {
		if (atomic_read(&used_fpgas[i]) && READ_ONCE(fpgas[i]->present)) {
			sc = fpgas[i];
			list->id[num_fpgas] = sc->id;
			list->num_chnls[num_fpgas] = sc->num_chnls;
			list->vendor_id[num_fpgas] = sc->vendor_id;
			list->device_id[num_fpgas] = sc->device_id;
			memcpy(list->name[num_fpgas], sc->name, 16*sizeof(char));
			num_fpgas++;
		}
	}
	mutex_unlock(&fpgas_mutex);
	// Zero out the rest
	for (i = num_fpgas; i < NUM_FPGAS; ++i) {
		list->id[i] = -1;
		list->num_chnls[i] = 0;
		list->vendor_id[i] = 0;
		list->device_id[i] = 0;
		memset(list->name[i], 0, 16*sizeof(char));
	}
	list->num_fpgas = num_fpgas;

	return 0;
}

static void fpga_release(struct kref * ref)
{
	kfree(container_of(ref, struct fpga_state, ref));
}

/*
 * Looks up the FPGA with the given id (from user space) and enters its I/O
 * gate: returns it with a reference and io_sem (read) held, to be given back
 * with fpga_put. Returns NULL with *err set if the id is out of range or not in
 * use (-EINVAL), or if the device was removed or is gone (-ENODEV).
 */
static struct fpga_state * fpga_get(long id, int * err)
{
	struct fpga_state * sc = NULL;

	*err = -EINVAL;
	if (id < 0 || id >= NUM_FPGAS)
		return NULL;
	mutex_lock(&fpgas_mutex);
	if (atomic_read(&used_fpgas[id])) {
		sc = fpgas[id];
		kref_get(&sc->ref);
	}
	mutex_unlock(&fpgas_mutex);
	if (sc == NULL)
		return NULL;
	down_read(&sc->io_sem);
	if (!READ_ONCE(sc->present)) {
		up_read(&sc->io_sem);
		kref_put(&sc->ref, fpga_release);
		*err = -ENODEV;
		return NULL;
	}
	return sc;
}

static void fpga_put(struct fpga_state * sc)
{
	up_read(&sc->io_sem);
	kref_put(&sc->ref, fpga_release);
}

/*
 * Ends every running transfer without touching the device (it is gone): they
 * see the new generation, release their memory and return.
 */
static void end_transfers(struct fpga_state * sc)
{
	int i;

	atomic_inc(&sc->reset_gen);
	for (i = 0; i < sc->num_chnls; ++i) {
		wake_up(&sc->send[i]->waitq);
		wake_up(&sc->recv[i]->waitq);
	}
}

/*
 * The device is gone (link down, powered off, fatal PCIe error): from now on no
 * register access, running transfers end and new I/O fails with -ENODEV. The
 * device stays registered until the PCI core removes it (hotplug) or it is
 * unbound / rescanned.
 */
static void mark_gone(struct fpga_state * sc)
{
	if (cmpxchg(&sc->present, 1, 0) != 1)
		return;
	smp_mb();	// present = 0 visible before the transfers are ended and their waiters woken
	pr_err("fpga:%d, device is gone (not responding); I/O fails until it is removed or rescanned\n", sc->id);
	end_transfers(sc);
}

/*
 * All-ones from a register means the device is gone or a reset is reading INFO;
 * config space tells them apart (a reset does not affect it).
 */
static void gone_check(struct work_struct * work)
{
	struct fpga_state * sc = container_of(work, struct fpga_state, gone_work);

	if (READ_ONCE(sc->present) && !READ_ONCE(sc->suspended) && !pci_device_is_present(sc->dev))
		mark_gone(sc);
}

/*
 * Periodic check, as the Windows driver: catches a device that vanished without
 * any interrupt or transfer to notice (e.g. powered off behind a live
 * Thunderbolt link). The read excludes resets (INFO reads make it all-ones).
 */
static void watchdog_fn(struct work_struct * work)
{
	struct fpga_state * sc = container_of(to_delayed_work(work), struct fpga_state, watchdog);
	unsigned int name;

	if (!READ_ONCE(sc->present))
		return;
	mutex_lock(&sc->reset_mutex);
	if (sc->suspended) {
		// System sleep: resume restarts the watchdog
		mutex_unlock(&sc->reset_mutex);
		return;
	}
	name = read_reg(sc, RIFFA_NAME_REG_OFF);
	mutex_unlock(&sc->reset_mutex);
	if (name == 0xFFFFFFFF && !pci_device_is_present(sc->dev))
		mark_gone(sc);
	if (READ_ONCE(sc->present))
		schedule_delayed_work(&sc->watchdog, msecs_to_jiffies(RIFFA_WATCHDOG_MS));
}

/*
 * Resets the driver for the specified FPGA. The fpga_state struct for all 
 * channels will be reset as will the FPGA itself. Returns 0, or -EINVAL if
 * the id is not valid.
 * Exclusive: the interrupt handler is kept out (reading INFO resets the core,
 * and register reads during it return all-ones). If a transfer was active, the
 * FPGA is reset again after a grace period (writes already in flight land
 * before the buffers are released). Then every active transfer returns, as
 * aborted with the words moved so far (the library returns -1000 - words).
 */
static void reset_fpga(struct fpga_state * sc)
{
	int i;
	int active = 0;
	unsigned long flags;

	mutex_lock(&sc->reset_mutex);
	// Stop channel register writes: a writer holds its channel lock, so taking
	// every lock once waits for the ones in progress
	WRITE_ONCE(sc->resetting, 1);
	for (i = 0; i < sc->num_chnls; ++i) {
		spin_lock_irqsave(&sc->send[i]->lock, flags);
		active |= sc->send[i]->active;
		spin_unlock_irqrestore(&sc->send[i]->lock, flags);
		spin_lock_irqsave(&sc->recv[i]->lock, flags);
		active |= sc->recv[i]->active;
		spin_unlock_irqrestore(&sc->recv[i]->lock, flags);
	}

	// Keep the interrupt handler out (waits for one running on another CPU)
	disable_irq(sc->irq);
	// Reset the FPGA
	read_reg(sc, INFO_REG_OFF);
	if (active) {
		msleep(RIFFA_RESET_GRACE_MS);
		read_reg(sc, INFO_REG_OFF);
	}

	// Reset all the channels: drop pending events, end the current generation
	for (i = 0; i < sc->num_chnls; ++i) {
		spin_lock_irqsave(&sc->send[i]->lock, flags);
		sc->send[i]->ev = 0;
		spin_unlock_irqrestore(&sc->send[i]->lock, flags);
		spin_lock_irqsave(&sc->recv[i]->lock, flags);
		sc->recv[i]->ev = 0;
		spin_unlock_irqrestore(&sc->recv[i]->lock, flags);
	}
	atomic_inc(&sc->reset_gen);
	WRITE_ONCE(sc->resetting, sc->suspended);	// stays blocked during system sleep
	enable_irq(sc->irq);

	// Wake the transfers: they see the new generation and return (each clears
	// its own BUSY flag, so a channel is never entered twice)
	for (i = 0; i < sc->num_chnls; ++i) {
		wake_up(&sc->send[i]->waitq);
		wake_up(&sc->recv[i]->waitq);
	}
	mutex_unlock(&sc->reset_mutex);
}

/*
 * True if another open file holds the lock of the device: its sends, receives
 * and resets are refused (as Windows: access denied).
 */
static inline int locked_by_other(struct fpga_state * sc, struct file * filp)
{
	int other;

	mutex_lock(&sc->lock);
	other = (sc->lockedFile != NULL && sc->lockedFile != filp);
	mutex_unlock(&sc->lock);
	return other;
}

static inline int reset(long id, struct file * filp)
{
	struct fpga_state * sc;
	int err;

	if ((sc = fpga_get(id, &err)) == NULL)
		return err;
	if (locked_by_other(sc, filp)) {
		fpga_put(sc);
		return -EACCES;
	}
	reset_fpga(sc);
	fpga_put(sc);
	return 0;
}

/*
 * Device reload, for firmware updaters (as the Windows driver's reload
 * request): reprogramming the FPGA resets its PCIe endpoint, which the kernel
 * does not notice on slots without hotplug. At the lock owner's close, the
 * device is removed and its bus rescanned, which probes the new firmware;
 * the rescan is retried while the FPGA boots.
 */
struct riffa_reload {
	struct work_struct work;
	struct pci_dev * dev;		// reference held until the device is removed
	int domain;
	unsigned int busnr;
	unsigned int devfn;
};

static void reload_fn(struct work_struct * work)
{
	struct riffa_reload * r = container_of(work, struct riffa_reload, work);
	struct pci_bus * bus;
	struct pci_dev * found;
	int i;

	pr_info("reloading device %04x:%02x:%02x.%d\n", r->domain, r->busnr,
		PCI_SLOT(r->devfn), PCI_FUNC(r->devfn));
	pci_lock_rescan_remove();
	found = pci_get_domain_bus_and_slot(r->domain, r->busnr, r->devfn);
	if (found == r->dev)		// not already removed (hotplug)
		pci_stop_and_remove_bus_device(r->dev);
	pci_dev_put(found);
	pci_unlock_rescan_remove();
	pci_dev_put(r->dev);

	for (i = 0; i < RIFFA_RELOAD_TRIES; ++i) {
		if (i > 0)
			msleep(1000);
		pci_lock_rescan_remove();
		bus = pci_find_bus(r->domain, r->busnr);
		if (bus != NULL)
			pci_rescan_bus(bus);
		found = pci_get_domain_bus_and_slot(r->domain, r->busnr, r->devfn);
		pci_unlock_rescan_remove();
		if (found != NULL) {
			pci_dev_put(found);
			pr_info("device %04x:%02x:%02x.%d found again after reload\n", r->domain,
				r->busnr, PCI_SLOT(r->devfn), PCI_FUNC(r->devfn));
			break;
		}
	}
	if (i == RIFFA_RELOAD_TRIES)
		pr_err("device %04x:%02x:%02x.%d not found after reload; rescan the bus when it is ready (echo 1 > /sys/bus/pci/rescan)\n",
			r->domain, r->busnr, PCI_SLOT(r->devfn), PCI_FUNC(r->devfn));
	kfree(r);
}

static void schedule_reload(struct fpga_state * sc)
{
	struct riffa_reload * r = kzalloc(sizeof(*r), GFP_KERNEL);

	if (r == NULL)
		return;
	INIT_WORK(&r->work, reload_fn);
	r->dev = pci_dev_get(sc->dev);
	r->domain = pci_domain_nr(sc->dev->bus);
	r->busnr = sc->dev->bus->number;
	r->devfn = sc->dev->devfn;
	queue_work(riffa_wq, &r->work);
}

/*
 * Reload request: only the lock owner, once (as Windows: invalid parameter for
 * a non-owner, busy if already requested).
 */
static inline int reload_request(long id, struct file * filp)
{
	struct fpga_state * sc;
	int err;

	if ((sc = fpga_get(id, &err)) == NULL)
		return err;
	mutex_lock(&sc->lock);
	if (sc->lockedFile != filp)
		err = -EINVAL;
	else if (sc->reload_requested)
		err = -EBUSY;
	else {
		sc->reload_requested = 1;
		err = 0;
	}
	mutex_unlock(&sc->lock);
	fpga_put(sc);
	return err;
}

static inline int fpga_lock(long id, struct file *filp)
{
	struct fpga_state * sc;
	int err;
	int status = 0;
	struct file_state* fst;
	
	if ((sc = fpga_get(id, &err)) == NULL)
		return err;

	//File already associated with a lock
	fst = (struct file_state*)filp->private_data;
	if (atomic_read(&fst->fpga_id) >= 0) {
		fpga_put(sc);
		return -1;
	}

	mutex_lock(&(sc->lock));
	if (sc->lockedFile == NULL)
	{
		sc->lockedFile = filp;
		atomic_set(&fst->fpga_id, id);
	}
	else
		status = -1;
	mutex_unlock(&(sc->lock));
	fpga_put(sc);
	return status;
}

static inline int fpga_unlock(long id, struct file *filp)
{
	struct fpga_state * sc;
	int err;
	int status = 0;
	struct file_state* fst;

	if ((sc = fpga_get(id, &err)) == NULL)
		return err;

	//File not associated with a lock
	fst = (struct file_state*)filp->private_data;
	if (atomic_read(&fst->fpga_id) < 0) {
		fpga_put(sc);
		return -1;
	}

	mutex_lock(&(sc->lock));
	if (sc->lockedFile == filp)
	{
		sc->lockedFile = NULL;
		atomic_set(&fst->fpga_id, -1);
	}
	else
		status = -1;
	mutex_unlock(&(sc->lock));
	fpga_put(sc);
	return status;
}

/*
 * Main entry point for reading and writing on the device. Return value depends 
 * on ioctlnum and expected behavior. See code for details.
 */
static long fpga_ioctl(struct file *filp, unsigned int ioctlnum, 
		unsigned long ioctlparam)
{	
	fpga_chnl_io io;
	fpga_info_list list;
	struct fpga_state * sc;
	long ret;
	int err;

	switch (ioctlnum) {
	case IOCTL_SEND:
		if (copy_from_user(&io, (void __user *)ioctlparam, sizeof(fpga_chnl_io))) {
			pr_err("cannot read ioctl user parameter.\n");
			return -EFAULT;
		}
		if ((sc = fpga_get(io.id, &err)) == NULL)
			return err;
		if (locked_by_other(sc, filp))
			ret = -EACCES;
		else
			ret = chnl_send_wrapcheck(sc, io.chnl, (const char __user *)io.data, io.len, io.offset,
					io.last, io.timeout);
		fpga_put(sc);
		return ret;
	case IOCTL_RECV:
		if (copy_from_user(&io, (void __user *)ioctlparam, sizeof(fpga_chnl_io))) {
			pr_err("cannot read ioctl user parameter.\n");
			return -EFAULT;
		}
		if ((sc = fpga_get(io.id, &err)) == NULL)
			return err;
		if (locked_by_other(sc, filp))
			ret = -EACCES;
		else
			ret = chnl_recv_wrapcheck(sc, io.chnl, (char __user *)io.data, io.len, io.timeout);
		fpga_put(sc);
		return ret;
	case IOCTL_LIST:
		list_fpgas(&list);
		if (copy_to_user((void __user *)ioctlparam, &list, sizeof(fpga_info_list))) {
			pr_err("cannot write ioctl user parameter.\n");
			return -EFAULT;
		}
		return 0;
	// The id comes from user space; fpga_get checks it (as a long, so values
	// that do not fit in an int are rejected too).
	case IOCTL_RESET:
		return reset((long)ioctlparam, filp);
	case IOCTL_LOCK:
		return fpga_lock((long)ioctlparam, filp);
	case IOCTL_UNLOCK:
		return fpga_unlock((long)ioctlparam, filp);
	case IOCTL_RELOADRQ:
		return reload_request((long)ioctlparam, filp);
	default:
		return -ENOTTY;
	}
	return 0;
}

static int fpga_close(struct inode* inode, struct file* filp)
{
	int id;
	struct file_state* fst;
	struct fpga_state * sc;
	int err;
	int must_reset = 0;
	int reload = 0;

	fst = (struct file_state*)filp->private_data;
	id = atomic_read(&fst->fpga_id);
	if (id >= 0)
	{
		// Nothing to do if the device was removed meanwhile
		if ((sc = fpga_get(id, &err)) != NULL)
		{
			mutex_lock(&(sc->lock));
			if (sc->lockedFile == filp)
			{
				must_reset = 1;
			}
			else
				pr_warn("Riffa device file lock not matching with fpga lock. System might not respond properly\n");
			mutex_unlock(&(sc->lock));

			if (must_reset)
			{
				reset_fpga(sc);
				mutex_lock(&(sc->lock));
				sc->lockedFile = NULL;
				reload = sc->reload_requested;
				sc->reload_requested = 0;
				mutex_unlock(&(sc->lock));
				if (reload)
					schedule_reload(sc);
			}
			fpga_put(sc);
		}
	}
	kfree(fst);
	return 0;
}

static int fpga_open(struct inode* inode, struct file *filp)
{
	struct file_state* fst;

	fst = kmalloc(sizeof(struct file_state), GFP_KERNEL);
	if (fst == NULL)
		return -ENOMEM;
	atomic_set(&fst->fpga_id,-1);
	filp->private_data = fst;
	return 0;
}


///////////////////////////////////////////////////////
// PCI DRIVER HANDLERS
///////////////////////////////////////////////////////

/*
 * Allocates and initializes chnl_dir structs for each channel. Returns the 
 * number of chnl_dir structs allocated.
 */
static inline int allocate_chnls(struct pci_dev *dev, struct fpga_state * sc)
{
	int i;
	dma_addr_t hw_addr;

	for (i = 0; i < sc->num_chnls; ++i) {
		// Allocate the recv struct
		sc->recv[i] = kzalloc(sizeof(struct chnl_dir), GFP_KERNEL);
		if (sc->recv[i] == NULL)
			return i;
		sc->recv[i]->flags = 0;
		init_waitqueue_head(&sc->recv[i]->waitq);
		spin_lock_init(&sc->recv[i]->lock);
		sc->recv[i]->buf_addr = pci_alloc_consistent(dev, sc->sg_buf_size, &hw_addr);
		sc->recv[i]->buf_hw_addr = hw_addr;
		if (sc->recv[i]->buf_addr == NULL) {
			kfree(sc->recv[i]);
			return i;
		}

		// Allocate the send struct
		sc->send[i] = kzalloc(sizeof(struct chnl_dir), GFP_KERNEL);
		if (sc->send[i] == NULL) {
			pci_free_consistent(dev, sc->sg_buf_size, sc->recv[i]->buf_addr, 
					(dma_addr_t)sc->recv[i]->buf_hw_addr);
			kfree(sc->recv[i]);
			return i;
		}
		sc->send[i]->flags = 0;
		init_waitqueue_head(&sc->send[i]->waitq);
		spin_lock_init(&sc->send[i]->lock);
		sc->send[i]->buf_addr = pci_alloc_consistent(dev, sc->sg_buf_size, &hw_addr);
		sc->send[i]->buf_hw_addr = hw_addr;
		if (sc->send[i]->buf_addr == NULL) {
			kfree(sc->send[i]);
			pci_free_consistent(dev, sc->sg_buf_size, sc->recv[i]->buf_addr, 
					(dma_addr_t)sc->recv[i]->buf_hw_addr);
			kfree(sc->recv[i]);
			return i;
		}
	}

	return i;
}

/*
 * Frees the chnl_dir structs of the channels 0..sc->num_chnls-1 and the arrays.
 */
static void free_chnls(struct pci_dev *dev, struct fpga_state * sc)
{
	int i;

	for (i = 0; i < sc->num_chnls; ++i) {
		pci_free_consistent(dev, sc->sg_buf_size, sc->send[i]->buf_addr,
				(dma_addr_t)sc->send[i]->buf_hw_addr);
		pci_free_consistent(dev, sc->sg_buf_size, sc->recv[i]->buf_addr,
				(dma_addr_t)sc->recv[i]->buf_hw_addr);
		kfree(sc->send[i]);
		kfree(sc->recv[i]);
	}
	kfree(sc->recv);
	kfree(sc->send);
}

/*
 * Called by the OS when the device is ready for access. Returns 0 on success,
 * negative value on failure. Every failure undoes the steps before it, in
 * reverse order.
 */
static int fpga_probe(struct pci_dev *dev, const struct pci_device_id *id)
{
	int i;
	int j;
	int error;
	struct fpga_state * sc;
	dma_addr_t hw_addr;
	unsigned int reg;
	u16 lnkctl_result = 0;
	u16 devctl_result = 0;
	u16 devctl2_result = 0;

	// Setup the PCIe device.
	error = pci_enable_device(dev);
	if (error < 0) {
		pr_err("pci_enable_device returned %d\n", error);
		return (-ENODEV);
	}

	// Enable bus master
	pci_set_master(dev);

	// Set the mask size
	error = pci_set_dma_mask(dev, DMA_BIT_MASK(64));
	if (!error)
		error = pci_set_consistent_dma_mask(dev, DMA_BIT_MASK(64));
	if (error) {
		pr_err("cannot set 64 bit DMA mode\n");
		goto err_disable;
	}

	// Allocate device structure.
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (sc == NULL) {
		error = -ENOMEM;
		goto err_disable;
	}
	atomic_set(&sc->reset_gen, 0);
	mutex_init(&sc->reset_mutex);
	kref_init(&sc->ref);
	init_rwsem(&sc->io_sem);
	sc->present = 1;
	INIT_WORK(&sc->gone_work, gone_check);
	INIT_DELAYED_WORK(&sc->watchdog, watchdog_fn);
	sc->lockedFile = NULL;
	mutex_init(&(sc->lock));
	snprintf(sc->name, sizeof(sc->name), "%s%d", pci_name(dev), 0);
	sc->vendor_id = dev->vendor;
	sc->device_id = dev->device;
	sc->dev = dev;
	pr_info("found FPGA with name: %s\n", sc->name);
	pr_info("vendor id: 0x%04X\n", sc->vendor_id);
	pr_info("device id: 0x%04X\n", sc->device_id);

	// Setup the BAR memory regions
	error = pci_request_regions(dev, sc->name);
	if (error < 0) {
		pr_err("pci_request_regions returned error: %d\n", error);
		error = -ENODEV;
		goto err_free_sc;
	}
	
	// PCI BAR 0
	sc->bar0_addr = pci_resource_start(dev, 0);
	sc->bar0_len = pci_resource_len(dev, 0);
	sc->bar0_flags = pci_resource_flags(dev, 0);
	pr_info("BAR 0 address: %llx\n", sc->bar0_addr);
	pr_info("BAR 0 length: %lld bytes\n", sc->bar0_len);
	if (sc->bar0_len != 1024) {
		pr_err("BAR 0 incorrect length\n");
		error = -ENODEV;
		goto err_release;
	}
	sc->bar0 = ioremap(sc->bar0_addr, sc->bar0_len);
	if (!sc->bar0) {
		pr_err("could not ioremap BAR 0\n");
		error = -ENODEV;
		goto err_release;
	}

	// Setup MSI interrupts (the handler is registered once the channel state exists)
	error = pci_enable_msi(dev);
	if (error != 0) {
		pr_err("pci_enable_msi returned error: %d\n", error);
		goto err_unmap;
	}

	// Save the PCIe settings changed below (16 bit registers: word accessors,
	// so the status registers next to them are not written)
	error = pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &devctl_result);
	if (!error)
		error = pcie_capability_read_word(dev, PCI_EXP_DEVCTL2, &devctl2_result);
	if (!error)
		error = pcie_capability_read_word(dev, PCI_EXP_LNKCTL, &lnkctl_result);
	if (error != 0) {
		pr_err("pcie_capability_read_word returned error: %d\n", error);
		error = pcibios_err_to_errno(error);
		goto err_msi;
	}
	sc->saved_devctl = devctl_result;
	sc->saved_devctl2 = devctl2_result;
	sc->saved_lnkctl = lnkctl_result;
	pr_info("PCIE_EXP_DEVCTL register: %x\n", devctl_result);
	pr_info("PCIE_EXP_DEVCTL2 register: %x\n", devctl2_result);
	pr_info("PCIE_EXP_LNKCTL register: %x\n", lnkctl_result);

	// Set extended tag bit, IDO bits, RCB to 128
	error = pcie_capability_set_word(dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_EXT_TAG);
	if (!error)
		error = pcie_capability_set_word(dev, PCI_EXP_DEVCTL2,
				PCI_EXP_DEVCTL2_IDO_REQ_EN | PCI_EXP_DEVCTL2_IDO_CMP_EN);
	if (!error)
		error = pcie_capability_set_word(dev, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_RCB);
	if (error != 0) {
		pr_err("pcie_capability_set_word returned error: %d\n", error);
		error = pcibios_err_to_errno(error);
		goto err_cfg;
	}

	// Read device configuration (reading INFO also resets the FPGA)
	reg = read_reg(sc, INFO_REG_OFF);
	sc->num_chnls = ((reg>>0) & 0xF);
	sc->num_sg = SG_ELEMS*((reg>>19) & 0xF);
	sc->sg_buf_size = SG_BUF_SIZE*((reg>>19) & 0xF);
	pr_info("number of channels: %d\n", ((reg>>0) & 0xF));
	pr_info("bus interface width: %d\n", ((reg>>19) & 0xF)<<5);
	pr_info("bus master enabled: %d\n", ((reg>>4) & 0x1));
	pr_info("negotiated link width: %d\n", ((reg>>5) & 0x3F));
	pr_info("negotiated link rate: %d MTs\n", ((reg>>11) & 0x3)*2500);
	pr_info("max downstream payload: %d bytes\n", 128<<((reg>>13) & 0x7));
	pr_info("max upstream payload: %d bytes\n", 128<<((reg>>16) & 0x7));

	error = -ENODEV;
	if (((reg>>4) & 0x1) != 1) {
		pr_err("bus master not enabled!\n");
		goto err_cfg;
	}

	if (((reg>>5) & 0x3F) == 0 || ((reg>>11) & 0x3) == 0) {
		pr_err("bad link parameters!\n");
		goto err_cfg;
	}

	if ((reg & 0xF) == 0 || (reg & 0xF) > MAX_CHNLS) {
		pr_err("bad number of channels!\n");
		goto err_cfg;
	}

	if (((reg>>19) & 0xF) == 0 || ((reg>>19) & 0xF) > MAX_BUS_WIDTH_PARAM) {
		pr_err("bad bus width!\n");
		goto err_cfg;
	}

	// Capabilities, on FPGAs that announce them (never read on the others)
	sc->caps = 0;
	if (reg & RIFFA_INFO_HAS_CAPS) {
		sc->caps = read_reg(sc, CAPS_REG_OFF);
		if (sc->caps == 0xFFFFFFFF)
			sc->caps = 0;
	}
	sc->has_cancel = ((sc->caps & RIFFA_CAP_CANCEL) != 0);
	if (strcmp(cancel, "on") == 0)
		sc->has_cancel = 1;
	else if (strcmp(cancel, "off") == 0)
		sc->has_cancel = 0;
	pr_info("capabilities: %08x, transfer cancel: %s\n", sc->caps, sc->has_cancel ? "yes" : "no");

	// Create chnl_dir structs.
	error = -ENOMEM;
	sc->recv = kcalloc(sc->num_chnls, sizeof(struct chnl_dir *), GFP_KERNEL);
	sc->send = kcalloc(sc->num_chnls, sizeof(struct chnl_dir *), GFP_KERNEL);
	if (sc->recv == NULL || sc->send == NULL) {
		pr_err("not enough memory to allocate chnl_dir arrays\n");
		sc->num_chnls = 0;
		goto err_chnls;
	}
	j = allocate_chnls(dev, sc);
	if (j < sc->num_chnls) {
		sc->num_chnls = j;
		pr_err("not enough memory to allocate chnl_dir structs\n");
		goto err_chnls;
	}

	// Create spill buffer (for overflow on receive).
	sc->spill_buf_addr = pci_alloc_consistent(dev, SPILL_BUF_SIZE, &hw_addr);
	sc->spill_buf_hw_addr = hw_addr;
	if (sc->spill_buf_addr == NULL) {
		pr_err("not enough memory to allocate spill buffer\n");
		goto err_chnls;
	}

	// Request an interrupt, now that everything the handler uses exists
	error = request_irq(dev->irq, intrpt_handler, IRQF_SHARED, sc->name, sc);
	if (error != 0) {
		pr_err("request_irq(%d) returned error: %d\n", dev->irq, error);
		goto err_spill;
	}
	sc->irq = dev->irq;
	pr_info("MSI setup on irq %d\n", dev->irq);

	// Reset the FPGA again: clears any interrupt state left from before the
	// handler was registered (a skipped interrupt would stall later ones)
	read_reg(sc, INFO_REG_OFF);

	// Save pointer to structure 
	pci_set_drvdata(dev, sc);
	sc->id = -1;
	mutex_lock(&fpgas_mutex);
	for (i = 0; i < NUM_FPGAS; i++) {
		if (!atomic_read(&used_fpgas[i])) {
			sc->id = i;
			fpgas[i] = sc;
			atomic_set(&used_fpgas[i], 1);
			break;
		}
	}
	mutex_unlock(&fpgas_mutex);
	if (sc->id == -1) {
		pr_err("could not save FPGA information, %d is limit.\n", NUM_FPGAS);
		pci_set_drvdata(dev, NULL);
		error = -ENOMEM;
		goto err_irq;
	}
	pr_info("saved FPGA with id: %d\n", sc->id);
	schedule_delayed_work(&sc->watchdog, msecs_to_jiffies(RIFFA_WATCHDOG_MS));

	return 0;

err_irq:
	free_irq(dev->irq, sc);
err_spill:
	pci_free_consistent(dev, SPILL_BUF_SIZE, sc->spill_buf_addr,
			(dma_addr_t)sc->spill_buf_hw_addr);
err_chnls:
	free_chnls(dev, sc);
err_cfg:
	pcie_capability_write_word(dev, PCI_EXP_LNKCTL, lnkctl_result);
	pcie_capability_write_word(dev, PCI_EXP_DEVCTL2, devctl2_result);
	pcie_capability_write_word(dev, PCI_EXP_DEVCTL, devctl_result);
err_msi:
	pci_disable_msi(dev);
err_unmap:
	iounmap(sc->bar0);
err_release:
	pci_release_regions(dev);
err_free_sc:
	kfree(sc);
err_disable:
	pci_disable_device(dev);
	return error;
}

/*
 * Called when the device is unloaded.
 */
static void fpga_remove(struct pci_dev *dev)
{
	struct fpga_state * sc;

	if ((sc = (struct fpga_state *)pci_get_drvdata(dev)) != NULL) {
		// No new ioctl can find the device from here on
		mutex_lock(&fpgas_mutex);
		atomic_set(&used_fpgas[sc->id], 0);
		fpgas[sc->id] = NULL;
		mutex_unlock(&fpgas_mutex);
		// Running transfers end: if the FPGA can still be reached, a reset
		// (with the grace period) stops its DMA first; if it is gone, nothing
		// can reach memory any more
		WRITE_ONCE(sc->present, 0);
		smp_mb();	// present = 0 visible before the reset and before the transfers are ended
		if (pci_device_is_present(dev))
			reset_fpga(sc);
		else
			end_transfers(sc);
		// Wait for every ioctl to leave the driver
		down_write(&sc->io_sem);
		up_write(&sc->io_sem);
		// Restore the PCIe settings probe changed (ExtTag, IDO, RCB)
		pcie_capability_write_word(dev, PCI_EXP_LNKCTL, sc->saved_lnkctl);
		pcie_capability_write_word(dev, PCI_EXP_DEVCTL2, sc->saved_devctl2);
		pcie_capability_write_word(dev, PCI_EXP_DEVCTL, sc->saved_devctl);
		// No watchdog, interrupt handler, device check or DMA from here on:
		// they use the state freed below
		cancel_delayed_work_sync(&sc->watchdog);
		free_irq(dev->irq, sc);
		cancel_work_sync(&sc->gone_work);
		pci_clear_master(dev);
		// Free structs, memory regions, etc.
		free_chnls(dev, sc);
		pci_free_consistent(dev, SPILL_BUF_SIZE, sc->spill_buf_addr, 
				(dma_addr_t)sc->spill_buf_hw_addr);
		iounmap(sc->bar0);
		kref_put(&sc->ref, fpga_release);	// freed now, or by the last fpga_put
	}
	pci_disable_msi(dev);
	pci_release_regions(dev);
	pci_disable_device(dev);
	pci_set_drvdata(dev, NULL);
}


/*
 * PCIe error (AER): a fatal or frozen link means the device is gone for this
 * driver (no recovery: the PCI core or a rescan brings it back).
 */
static pci_ers_result_t fpga_error_detected(struct pci_dev *dev, pci_channel_state_t state)
{
	struct fpga_state * sc = (struct fpga_state *)pci_get_drvdata(dev);

	if (state == pci_channel_io_normal)
		return PCI_ERS_RESULT_CAN_RECOVER;
	if (sc != NULL)
		mark_gone(sc);
	return PCI_ERS_RESULT_DISCONNECT;
}

static const struct pci_error_handlers fpga_err_handler = {
	.error_detected = fpga_error_detected,
};

/*
 * Reboot / kexec: stop the FPGA so it cannot DMA into the next kernel's memory.
 */
static void fpga_shutdown(struct pci_dev *dev)
{
	struct fpga_state * sc = (struct fpga_state *)pci_get_drvdata(dev);

	if (sc != NULL && READ_ONCE(sc->present) && pci_device_is_present(dev))
		reset_fpga(sc);
	pci_clear_master(dev);
}

/*
 * System sleep (suspend to RAM or idle, hibernate), as the Windows driver's
 * D0Exit/D0Entry: before power-down the watchdog stops and the FPGA is reset
 * (stops any DMA; transfers still running end as aborted), and channel
 * register writes stay blocked until resume. User tasks are frozen by then, so
 * no new transfer starts. The PCI core saves and restores the config space.
 */
static int __maybe_unused fpga_suspend(struct device *d)
{
	struct fpga_state * sc = (struct fpga_state *)pci_get_drvdata(to_pci_dev(d));

	if (sc == NULL)
		return 0;
	mutex_lock(&sc->reset_mutex);
	WRITE_ONCE(sc->suspended, 1);
	WRITE_ONCE(sc->resetting, 1);
	mutex_unlock(&sc->reset_mutex);
	cancel_delayed_work_sync(&sc->watchdog);
	cancel_work_sync(&sc->gone_work);
	if (READ_ONCE(sc->present) && pci_device_is_present(to_pci_dev(d)))
		reset_fpga(sc);
	return 0;
}

/*
 * After power returns the FPGA may have lost its configuration and be
 * reloading it, or be gone: if it does not answer, it is marked gone (a
 * reload request or a bus rescan brings it back). Otherwise it is reset (INFO
 * read, as Windows' D0Entry), register writes are allowed again and the
 * watchdog restarts.
 */
static int __maybe_unused fpga_resume(struct device *d)
{
	struct fpga_state * sc = (struct fpga_state *)pci_get_drvdata(to_pci_dev(d));

	if (sc == NULL)
		return 0;
	mutex_lock(&sc->reset_mutex);
	WRITE_ONCE(sc->suspended, 0);
	mutex_unlock(&sc->reset_mutex);
	if (!READ_ONCE(sc->present))
		return 0;
	if (!pci_device_is_present(to_pci_dev(d))) {
		mark_gone(sc);
		return 0;
	}
	reset_fpga(sc);		// also clears resetting (suspended is 0)
	schedule_delayed_work(&sc->watchdog, msecs_to_jiffies(RIFFA_WATCHDOG_MS));
	return 0;
}

static SIMPLE_DEV_PM_OPS(fpga_pm_ops, fpga_suspend, fpga_resume);


///////////////////////////////////////////////////////
// MODULE INIT/EXIT FUNCTIONS
///////////////////////////////////////////////////////

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,8,0)
static DEFINE_PCI_DEVICE_TABLE(fpga_ids) =
#else
static const struct pci_device_id fpga_ids[] =
#endif
{
	{PCI_DEVICE(VENDOR_ID0, PCI_ANY_ID)},
	{PCI_DEVICE(VENDOR_ID1, PCI_ANY_ID)},
	{0},
};

MODULE_DEVICE_TABLE(pci, fpga_ids);
static struct pci_driver fpga_driver = {
	.name		= DEVICE_NAME,
	.id_table	= fpga_ids,
	.probe		= fpga_probe,
	.remove		= fpga_remove,
	.shutdown	= fpga_shutdown,
	.err_handler	= &fpga_err_handler,
	.driver.pm	= &fpga_pm_ops,
};

static const struct file_operations fpga_fops = {
	.owner			= THIS_MODULE,
	.unlocked_ioctl	= fpga_ioctl,
	.open 			= fpga_open,
	.release		= fpga_close
};

/*
 * Called to initialize the PCI device. The character device comes first and the
 * PCI driver last, so that probe never runs for a module that fails to load;
 * every failure undoes the steps before it.
 */
static int __init fpga_init(void) 
{	
	int i;
	int error;
	struct device * cdev;

	for (i = 0; i < NUM_FPGAS; i++)
		atomic_set(&used_fpgas[i], 0);

	error = register_chrdev(MAJOR_NUM, DEVICE_NAME, &fpga_fops);
	if (error < 0) {
		pr_err("register_chrdev returned %d\n", error);
		return (error);
	}

	#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
		mymodule_class = class_create(THIS_MODULE, DEVICE_NAME);
	#else
		mymodule_class = class_create(DEVICE_NAME);
	#endif

	if (IS_ERR(mymodule_class)) {
		error = PTR_ERR(mymodule_class);
		pr_err("class_create() returned %d\n", error);
		goto err_chrdev;
	}

	devt = MKDEV(MAJOR_NUM, 0);
	cdev = device_create(mymodule_class, NULL, devt, "%s", DEVICE_NAME);
	if (IS_ERR(cdev)) {
		error = PTR_ERR(cdev);
		pr_err("device_create() returned %d\n", error);
		goto err_class;
	}

	riffa_wq = alloc_ordered_workqueue("riffa", 0);
	if (riffa_wq == NULL) {
		error = -ENOMEM;
		goto err_device;
	}

	error = pci_register_driver(&fpga_driver);
	if (error != 0) {
		pr_err("pci_module_register returned %d\n", error);
		goto err_wq;
	}

	return 0;

err_wq:
	destroy_workqueue(riffa_wq);
err_device:
	device_destroy(mymodule_class, devt);
err_class:
	class_destroy(mymodule_class);
err_chrdev:
	unregister_chrdev(MAJOR_NUM, DEVICE_NAME);
	return error;
}

/*
 * Called to destroy the PCI device (reverse order of fpga_init).
 */
static void __exit fpga_exit(void)
{
	destroy_workqueue(riffa_wq);	// lets a pending reload finish first
	pci_unregister_driver(&fpga_driver);
	device_destroy(mymodule_class, devt); 
	class_destroy(mymodule_class);
	unregister_chrdev(MAJOR_NUM, DEVICE_NAME);
}

module_init(fpga_init);
module_exit(fpga_exit);

