#ifndef __PAMS_DEV_H__
#define __PAMS_DEV_H__

#include <stdint.h>
#include <stdbool.h>

bool PAMSdev_init(uint8_t* macaddr, uint32_t cpu_type);
void PAMSdev_send(void);
unsigned int PAMSdev_poll(void);
void PAMSdev_done(void);

#endif /* __PAMS_DEV_H__ */
