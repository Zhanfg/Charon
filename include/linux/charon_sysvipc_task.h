/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CHARON_SYSVIPC_TASK_H
#define _LINUX_CHARON_SYSVIPC_TASK_H

#include <linux/sem.h>
#include <linux/shm.h>

#ifdef CONFIG_CHARON_SYSVIPC_TASK_STORAGE
struct charon_task_ipc {
	struct sysv_sem sem;
	struct sysv_shm shm;
};

struct charon_task_ipc *charon_task_ipc(struct task_struct *task);

#define charon_task_sysvsem(task) (charon_task_ipc(task)->sem)
#define charon_task_sysvshm(task) (charon_task_ipc(task)->shm)
#else
#define charon_task_sysvsem(task) ((task)->sysvsem)
#define charon_task_sysvshm(task) ((task)->sysvshm)
#endif

#endif /* _LINUX_CHARON_SYSVIPC_TASK_H */
