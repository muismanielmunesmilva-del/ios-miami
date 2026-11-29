/*
 * Experimental writable RAM disk for /private/var in the rootpid1 bring-up.
 * Kernel memory only, initialised from a generated HFS+ template
 * (miami/userspace/var_template.py); nothing is written to any local disk and
 * nothing persists across a reboot. init mounts it read-write on the remote
 * root's /private/var before the chroot into that root.
 */
#if defined(ARM64_BOARD_CONFIG_MIAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include "var_template.h"

#define VAR_SECTOR 512u
#define VAR_MAX_IO (1024u * 1024u)
#define VAR_STATS_SECONDS 30u
#define VAR_DEVICE_PATH "/dev/miamivar0"

/* Kernel globals (osfmk vm_resident.c, bsd kern_memorystatus.c). */
extern unsigned int vm_page_free_count;
extern unsigned int memorystatus_level;

static struct {
	uint8_t *base;
	int major;
	bool ready;
	bool error_reported;
} vb;

int miami_var_block_start(void);

static int
var_block_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return vb.ready ? 0 : ENXIO;
}

static int
var_block_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static void
var_block_strategy(buf_t bp)
{
	daddr64_t sector = buf_blkno(bp);
	uint32_t count = buf_count(bp);
	uint64_t offset = (uint64_t)sector * VAR_SECTOR;
	caddr_t addr = NULL;
	int error = 0;

	buf_setresid(bp, count);
	if (!vb.ready) {
		error = ENXIO;
	} else if (sector < 0 || offset > MIAMI_VAR_IMAGE_BYTES || count > MIAMI_VAR_IMAGE_BYTES - offset) {
		error = EINVAL;
	} else if (count != 0) {
		error = buf_map(bp, &addr);
		if (error == 0) {
			if (addr == NULL) {
				error = EIO;
			} else if (buf_flags(bp) & B_READ) {
				memcpy(addr, vb.base + offset, count);
			} else {
				memcpy(vb.base + offset, addr, count);
			}
			(void)buf_unmap(bp);
		}
	}
	if (error == 0) {
		buf_setresid(bp, 0);
	} else {
		if (!vb.error_reported) {
			vb.error_reported = true;
			printf("MIAMI VAR: I/O error %d sector=%lld bytes=%u\n", error, (long long)sector, count);
		}
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
var_block_ioctl(__unused dev_t dev, u_long cmd, caddr_t data,
    __unused int flags, __unused struct proc *p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE: *(uint32_t *)data = VAR_SECTOR; return 0;
	case DKIOCGETPHYSICALBLOCKSIZE: *(uint32_t *)data = VAR_SECTOR; return 0;
	case DKIOCSETBLOCKSIZE: return *(uint32_t *)data == VAR_SECTOR ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT: *(uint64_t *)data = MIAMI_VAR_IMAGE_BYTES / VAR_SECTOR; return 0;
	case DKIOCISWRITABLE: *(uint32_t *)data = 1; return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD: *(uint64_t *)data = VAR_MAX_IO / VAR_SECTOR; return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE: *(uint64_t *)data = VAR_MAX_IO / VAR_SECTOR; return 0;
	case DKIOCGETFEATURES: *(uint32_t *)data = 0; return 0;
	case DKIOCSYNCHRONIZE: return 0;               /* RAM: nothing to flush */
	case DKIOCSYNCHRONIZECACHE: return 0;
	default: return ENOTTY;
	}
}

static int
var_block_psize(__unused dev_t dev)
{
	return vb.ready ? (int)(MIAMI_VAR_IMAGE_BYTES / VAR_SECTOR) : -1;
}

static const struct bdevsw var_block_bdevsw = {
	.d_open = var_block_open, .d_close = var_block_close,
	.d_strategy = var_block_strategy, .d_ioctl = var_block_ioctl,
	.d_dump = eno_dump, .d_psize = var_block_psize, .d_type = D_DISK,
};

/*
 * Diagnostics only: every VAR_STATS_SECONDS print free memory, the
 * memorystatus level (percent of memory available) and the free space of the
 * mounted /private/var, so memory pressure or a full /var shows on the console.
 */
struct var_stats {
	bool found;
	uint64_t free_bytes, total_bytes;
};

static int
var_stats_callout(mount_t mp, void *arg)
{
	struct var_stats *st = arg;
	struct vfsstatfs *sf = vfs_statfs(mp);

	if (strncmp(sf->f_mntfromname, VAR_DEVICE_PATH, sizeof(sf->f_mntfromname)) != 0) {
		return VFS_RETURNED;
	}
	(void)vfs_update_vfsstat(mp, vfs_context_kernel(), VFS_KERNEL_EVENT);
	st->found = true;
	st->free_bytes = sf->f_bfree * (uint64_t)sf->f_bsize;
	st->total_bytes = sf->f_blocks * (uint64_t)sf->f_bsize;
	return VFS_RETURNED_DONE;
}

static void
var_stats_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint64_t min_free = UINT64_MAX;

	for (;;) {
		struct var_stats st = { 0 };
		uint64_t free_mem = (uint64_t)vm_page_free_count * PAGE_SIZE;

		(void)vfs_iterate(0, var_stats_callout, &st);
		if (st.found) {
			if (st.free_bytes < min_free) min_free = st.free_bytes;
			printf("MIAMI MEM: free %llu MiB, level %u%%; /var free %llu of %llu MiB (min %llu MiB)\n",
			    free_mem >> 20, memorystatus_level, st.free_bytes >> 20, st.total_bytes >> 20,
			    min_free >> 20);
		} else {
			printf("MIAMI MEM: free %llu MiB, level %u%%; /var not mounted\n",
			    free_mem >> 20, memorystatus_level);
		}
		assert_wait_timeout((event_t)&vb, THREAD_UNINT, VAR_STATS_SECONDS, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

int
miami_var_block_start(void)
{
	size_t used = 0;

	if (vb.ready) return 0;
	vb.base = kalloc_data(MIAMI_VAR_IMAGE_BYTES, Z_WAITOK | Z_ZERO);
	if (vb.base == NULL) {
		printf("MIAMI VAR: cannot allocate %u MiB\n", MIAMI_VAR_IMAGE_BYTES >> 20);
		return ENOMEM;
	}
	for (unsigned i = 0; i < MIAMI_VAR_RUNS; i++) {
		size_t off = (size_t)miami_var_runs[i][0] * MIAMI_VAR_BLOCK;
		size_t len = (size_t)miami_var_runs[i][1] * MIAMI_VAR_BLOCK;
		if (off > MIAMI_VAR_IMAGE_BYTES || len > MIAMI_VAR_IMAGE_BYTES - off ||
		    len > sizeof(miami_var_data) - used) {
			goto bad_template;
		}
		memcpy(vb.base + off, miami_var_data + used, len);
		used += len;
	}
	if (used != sizeof(miami_var_data) || vb.base[1024] != 'H' ||
	    (vb.base[1025] != 'X' && vb.base[1025] != '+')) {
		goto bad_template;
	}
	vb.major = bdevsw_add(-1, &var_block_bdevsw);
	if (vb.major < 0) goto fail;
	vb.ready = true;
	if (devfs_make_node(makedev(vb.major, 0), DEVFS_BLOCK,
	    UID_ROOT, GID_OPERATOR, 0640, "miamivar0") == NULL) {
		vb.ready = false;
		bdevsw_remove(vb.major, &var_block_bdevsw);
		goto fail;
	}
	printf("MIAMI VAR: writable RAM /dev/miamivar0 registered (%u MiB, %u template runs)\n",
	    MIAMI_VAR_IMAGE_BYTES >> 20, MIAMI_VAR_RUNS);
	thread_t stats;
	if (kernel_thread_start(var_stats_thread, NULL, &stats) == KERN_SUCCESS) {
		thread_deallocate(stats);
	} else {
		printf("MIAMI VAR: could not start memory statistics\n");
	}
	return 0;
bad_template:
	printf("MIAMI VAR: template invalid\n");
fail:
	kfree_data(vb.base, MIAMI_VAR_IMAGE_BYTES);
	vb.base = NULL;
	return ENXIO;
}
#endif
