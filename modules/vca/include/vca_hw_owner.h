/*
 * Intel VCA Software Stack (VCASS)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2, as
 * published by the Free Software Foundation.
 *
 * Pinning the hardware driver behind a client device file.
 *
 * vca_csm, vca_mgr, vca_mgr_extd, vop and vcablk_bckend call into plx87xx
 * (hw_ops) on behalf of an open file, but their fops .owner only pins the
 * client module. vca_get_hw_owner() takes a reference on the module of the
 * driver bound to @parent (plx87xx), so "rmmod plx87xx" fails with EBUSY
 * while such a file is open instead of freeing the code and the device the
 * file still uses. Call it from open() while the device is known to be
 * registered (misc_open() holds misc_mtx; vca_csm holds its list mutex) and
 * module_put() the result in release().
 */
#ifndef _VCA_HW_OWNER_H_
#define _VCA_HW_OWNER_H_

#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>

/* NULL if @parent has no driver (nothing to pin), ERR_PTR if it is going away */
static inline struct module *vca_get_hw_owner(struct device *parent)
{
	struct module *owner;

	if (!parent || !parent->driver)
		return NULL;
	owner = parent->driver->owner;
	if (!try_module_get(owner))
		return ERR_PTR(-ENODEV);
	return owner;
}

#endif /* _VCA_HW_OWNER_H_ */
