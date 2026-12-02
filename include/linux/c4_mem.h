/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_C4_MEM_H
#define _LINUX_C4_MEM_H

#include <linux/types.h>

#define C4_PRCTL_MAGIC  0x43345052 /* "C4PR" */
#define C4_KEY_MAGIC    0x8F3A19C74D2E6B01ULL

#define C4_CMD_PING         0x01
#define C4_CMD_GET_MOD_BASE 0x02
#define C4_CMD_READ_BATCH   0x03
#define C4_CMD_HANDSHAKE    0x04
#define C4_CMD_TOUCH        0x05

#define C4_TOUCH_DOWN       1
#define C4_TOUCH_MOVE       2
#define C4_TOUCH_UP         3

#define C4_MAX_BATCH_ITEMS  256
#define C4_MAX_ITEM_SIZE    (1024 * 1024)

struct c4_touch_req {
	__u32 action;
	__s32 x;
	__s32 y;
	__u16 major;
	__u16 width;
};

struct c4_mod_req {
	__s32 pid;
	__u32 _pad;
	char name[64];
	__u64 base;
	__u64 size;
};

struct c4_read_item {
	__u64 va;
	__u64 dst;
	__u32 size;
	__s32 status;
};

struct c4_batch_req {
	__s32 pid;
	__u32 count;
	__u64 items_ptr;
};

bool c4_prctl_handler(unsigned long cmd, unsigned long arg_ptr,
		      unsigned long arg5, long *ret_err);
int c4_touch_inject(int action, int x, int y, int major, int width);

#endif /* _LINUX_C4_MEM_H */
