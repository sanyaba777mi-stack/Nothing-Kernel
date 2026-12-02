// SPDX-License-Identifier: GPL-2.0
#include <linux/c4_mem.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/pgtable.h>

static struct task_struct *c4_get_task_by_pid(pid_t pid)
{
	struct task_struct *task;

	if (pid <= 0 || pid == current->tgid)
		return NULL;

	rcu_read_lock();
	task = pid_task(find_vpid(pid), PIDTYPE_PID);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();

	return task;
}

/*
 * Translate a single page-aligned or unaligned VA in target mm (mmap_sem held)
 * and copy up to PAGE_SIZE bytes into kbuf without sleeping under ptl.
 */
static int c4_read_page_slice(struct mm_struct *mm, unsigned long va,
			      void *kbuf, size_t len)
{
	pgd_t *pgd;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep, pte;
	spinlock_t *ptl;
	unsigned long pfn;
	struct page *page;
	unsigned long page_off;

	pgd = pgd_offset(mm, va);
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return -EFAULT;

	pud = pud_offset(pgd, va);
	if (pud_none(*pud) || pud_bad(*pud))
		return -EFAULT;

	if (pud_sect(*pud)) {
		pfn = pud_pfn(*pud) + ((va & ~PUD_MASK) >> PAGE_SHIFT);
		if (!pfn_valid(pfn))
			return -EFAULT;
		page = pfn_to_page(pfn);
		page_off = va & ~PAGE_MASK;
		memcpy(kbuf, (const char *)page_address(page) + page_off, len);
		return 0;
	}

	pmd = pmd_offset(pud, va);
	if (pmd_none(*pmd))
		return -EFAULT;

	if (pmd_sect(*pmd) || pmd_trans_huge(*pmd)) {
		pfn = pmd_pfn(*pmd) + ((va & ~PMD_MASK) >> PAGE_SHIFT);
		if (!pfn_valid(pfn))
			return -EFAULT;
		page = pfn_to_page(pfn);
		page_off = va & ~PAGE_MASK;
		memcpy(kbuf, (const char *)page_address(page) + page_off, len);
		return 0;
	}

	if (pmd_bad(*pmd))
		return -EFAULT;

	ptep = pte_offset_map_lock(mm, pmd, va, &ptl);
	pte = *ptep;
	if (!pte_present(pte)) {
		pte_unmap_unlock(ptep, ptl);
		return -EFAULT;
	}

	pfn = pte_pfn(pte);
	if (!pfn_valid(pfn)) {
		pte_unmap_unlock(ptep, ptl);
		return -EFAULT;
	}

	page = pfn_to_page(pfn);
	page_off = va & ~PAGE_MASK;
	memcpy(kbuf, (const char *)page_address(page) + page_off, len);
	pte_unmap_unlock(ptep, ptl);

	return 0;
}

static int c4_read_va_range(struct mm_struct *mm, unsigned long va,
			    unsigned long user_dst, size_t size, void *kbuf)
{
	size_t done = 0;

	while (done < size) {
		unsigned long cur_va = va + done;
		size_t page_rem = PAGE_SIZE - (cur_va & ~PAGE_MASK);
		size_t chunk = min(size - done, page_rem);
		int ret;

		ret = c4_read_page_slice(mm, cur_va, kbuf, chunk);
		if (ret)
			return ret;

		if (copy_to_user((void __user *)(user_dst + done), kbuf, chunk))
			return -EFAULT;

		done += chunk;
	}

	return 0;
}

static long c4_cmd_get_mod_base(unsigned long arg_ptr)
{
	struct c4_mod_req req;
	struct task_struct *task;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	char hdr[4];
	void *kbuf;
	long ret = -ENOENT;

	if (copy_from_user(&req, (const void __user *)arg_ptr, sizeof(req)))
		return -EFAULT;

	req.name[sizeof(req.name) - 1] = '\0';
	if (!req.name[0])
		return -EINVAL;

	task = c4_get_task_by_pid(req.pid);
	if (!task)
		return -ESRCH;

	mm = get_task_mm(task);
	if (!mm) {
		put_task_struct(task);
		return -EINVAL;
	}

	kbuf = (void *)__get_free_page(GFP_KERNEL);
	if (!kbuf) {
		mmput(mm);
		put_task_struct(task);
		return -ENOMEM;
	}

	req.base = 0;
	req.size = 0;

	down_read(&mm->mmap_sem);
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		const char *dname;

		if (!vma->vm_file)
			continue;
		if (vma->vm_pgoff != 0 || !(vma->vm_flags & VM_READ))
			continue;

		dname = vma->vm_file->f_path.dentry->d_name.name;
		if (strcmp(dname, req.name) != 0)
			continue;

		if (c4_read_page_slice(mm, vma->vm_start, kbuf, 4) == 0) {
			memcpy(hdr, kbuf, 4);
			if (hdr[0] == 0x7f && hdr[1] == 'E' &&
			    hdr[2] == 'L' && hdr[3] == 'F') {
				req.base = vma->vm_start;
				req.size = vma->vm_end - vma->vm_start;
				ret = 0;
				break;
			}
		}
	}
	up_read(&mm->mmap_sem);

	free_page((unsigned long)kbuf);
	mmput(mm);
	put_task_struct(task);

	if (ret == 0 && copy_to_user((void __user *)arg_ptr, &req, sizeof(req)))
		return -EFAULT;

	return ret;
}

static long c4_cmd_read_batch(unsigned long arg_ptr)
{
	struct c4_batch_req req;
	struct c4_read_item item;
	struct task_struct *task;
	struct mm_struct *mm;
	void *kbuf;
	u32 i;

	if (copy_from_user(&req, (const void __user *)arg_ptr, sizeof(req)))
		return -EFAULT;

	if (req.count == 0 || req.count > C4_MAX_BATCH_ITEMS)
		return -EINVAL;

	task = c4_get_task_by_pid(req.pid);
	if (!task)
		return -ESRCH;

	mm = get_task_mm(task);
	if (!mm) {
		put_task_struct(task);
		return -EINVAL;
	}

	kbuf = (void *)__get_free_page(GFP_KERNEL);
	if (!kbuf) {
		mmput(mm);
		put_task_struct(task);
		return -ENOMEM;
	}

	down_read(&mm->mmap_sem);
	for (i = 0; i < req.count; i++) {
		unsigned long item_ua = req.items_ptr + (unsigned long)i * sizeof(item);

		if (copy_from_user(&item, (const void __user *)item_ua, sizeof(item))) {
			up_read(&mm->mmap_sem);
			free_page((unsigned long)kbuf);
			mmput(mm);
			put_task_struct(task);
			return -EFAULT;
		}

		if (item.size == 0 || item.size > C4_MAX_ITEM_SIZE || !item.va || !item.dst) {
			item.status = -EINVAL;
		} else {
			item.status = c4_read_va_range(mm, item.va, item.dst,
						       item.size, kbuf);
		}

		if (copy_to_user((void __user *)(item_ua + offsetof(struct c4_read_item, status)),
				 &item.status, sizeof(item.status))) {
			up_read(&mm->mmap_sem);
			free_page((unsigned long)kbuf);
			mmput(mm);
			put_task_struct(task);
			return -EFAULT;
		}
	}
	up_read(&mm->mmap_sem);

	free_page((unsigned long)kbuf);
	mmput(mm);
	put_task_struct(task);

	return 0;
}

static DEFINE_SPINLOCK(c4_owner_lock);
static pid_t c4_owner_tgid;

static bool c4_check_or_bind_owner(bool force_rebind)
{
	pid_t cur = current->tgid;
	pid_t owner;
	bool alive = false;
	unsigned long flags;

	spin_lock_irqsave(&c4_owner_lock, flags);
	owner = c4_owner_tgid;
	if (owner == 0 || owner == cur) {
		c4_owner_tgid = cur;
		spin_unlock_irqrestore(&c4_owner_lock, flags);
		return true;
	}
	spin_unlock_irqrestore(&c4_owner_lock, flags);

	/* Check if previous owner is still alive; auto-release if exited */
	rcu_read_lock();
	{
		struct task_struct *t = pid_task(find_vpid(owner), PIDTYPE_PID);
		if (t && !(t->flags & PF_EXITING))
			alive = true;
	}
	rcu_read_unlock();

	if (alive && !force_rebind)
		return false;

	spin_lock_irqsave(&c4_owner_lock, flags);
	if (c4_owner_tgid == owner)
		c4_owner_tgid = cur;
	spin_unlock_irqrestore(&c4_owner_lock, flags);
	return true;
}

static long c4_cmd_touch(unsigned long arg_ptr)
{
	struct c4_touch_req req;

	if (copy_from_user(&req, (const void __user *)arg_ptr, sizeof(req)))
		return -EFAULT;

	return c4_touch_inject((int)req.action, (int)req.x, (int)req.y,
			       (int)req.major, (int)req.width);
}

bool c4_prctl_handler(unsigned long cmd, unsigned long arg_ptr,
		      unsigned long arg5, long *ret_err)
{
	(void)arg5;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID))
		return false;

	if (!c4_check_or_bind_owner(cmd == C4_CMD_HANDSHAKE))
		return false;

	switch (cmd) {
	case C4_CMD_PING:
	case C4_CMD_HANDSHAKE:
		*ret_err = 0x43344F4B; /* "C4OK" */
		return true;
	case C4_CMD_GET_MOD_BASE:
		*ret_err = c4_cmd_get_mod_base(arg_ptr);
		return true;
	case C4_CMD_READ_BATCH:
		*ret_err = c4_cmd_read_batch(arg_ptr);
		return true;
	case C4_CMD_TOUCH:
		*ret_err = c4_cmd_touch(arg_ptr);
		return true;
	default:
		return false;
	}
}
