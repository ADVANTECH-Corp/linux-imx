#ifndef _TCA9538_P0_SYNC_H_
#define _TCA9538_P0_SYNC_H_

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <stdint.h>
#endif

#define SYNC_DEV_PATH       "/dev/tca9538_p0_sync"
#define SYNC_IOC_MAGIC      'T'

#define SYNC_IOC_GET_P0     _IOR(SYNC_IOC_MAGIC, 1, int)
#define SYNC_IOC_SET_P0     _IOW(SYNC_IOC_MAGIC, 2, int)

#ifndef __KERNEL__
#ifdef __cplusplus
extern "C" {
#endif

int tca9538_sync_open(void);
void tca9538_sync_close(void);
int tca9538_p0_get(int *state);
int tca9538_p0_set(int state);

#ifdef __cplusplus
}
#endif
#endif /* !__KERNEL__ */

#endif /* _TCA9538_P0_SYNC_H_ */

