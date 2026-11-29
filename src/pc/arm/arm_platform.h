#ifndef ARM_PLATFORM_H
#define ARM_PLATFORM_H
#include <stdint.h>
/* Console (AGSP) build glue: ini file, log, Home-to-quit. */
int arm_cfg_int(const char *key, int def);
void arm_log(const char *fmt, ...);
void arm_log_open(void);
void arm_exit_now(void);
void arm_home_poll(void);
extern volatile uint64_t arm_pad_guide_ms;   /* last time a pad's Guide/PS button was seen down */
uint64_t arm_now_ms(void);
#endif
