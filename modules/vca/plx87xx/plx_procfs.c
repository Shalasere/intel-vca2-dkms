/*
 * Intel VCA Software Stack (VCASS)
 *
 * Copyright(c) 2017 Intel Corporation.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2, as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * The full GNU General Public License is included in this distribution in
 * the file called "COPYING".
 *
 * Intel PLX87XX VCA PCIe driver
 */
#include "plx_procfs.h"
#include <linux/sched.h>
#include <linux/proc_fs.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/module.h>

static DECLARE_WAIT_QUEUE_HEAD( queue);
static volatile bool pollin;
static bool singleOpen= 0;
static struct proc_dir_entry *entry;


static __poll_t poll(struct file *file, poll_table *table)
{
	poll_wait( file, &queue, table);
	if( pollin)
	{
		pollin= 0;
		return POLLIN;

	}
	return 0;
}


/*
 * proc_ops has no owner and the poll wait queue is in this module: an open
 * file (vcactld) pins plx87xx, so rmmod returns EBUSY instead of freeing the
 * queue under a poller.
 */
static int open(struct inode *inode, struct file *file)
{
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;
	if(!singleOpen)
	{
		singleOpen= true;
		return 0;
	}
	module_put(THIS_MODULE);
	return -EBUSY;
}


static int release(struct inode* i, struct file* f)
{
	singleOpen= false;
	module_put(THIS_MODULE);
	return 0;
}


static const struct proc_ops os_reboot=
{
    .proc_open    = open,
    .proc_poll    = poll,
    .proc_release = release
};


void plx_reboot_notify()
{
	pollin= POLLIN;
	wake_up( &queue);
}


int __init plx_init_procfs(void)
{
	init_waitqueue_head( &queue);
	entry= proc_create( "vca_os_reboot", 0, NULL, &os_reboot);
	return !!entry;
}


void plx_exit_procfs(void)
{
	if (entry) {
		proc_remove(entry);
		entry = NULL;
	}
}
