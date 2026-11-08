/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_IRQ_H_
#define _LOONGGPU_IRQ_H_

struct loonggpu_device;

int loonggpu_irq_install(struct loonggpu_device *adev);
void loonggpu_irq_uninstall(struct loonggpu_device *adev);

#endif /* _LOONGGPU_IRQ_H_ */
