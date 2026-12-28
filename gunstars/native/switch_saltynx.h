/* SaltyNX FPS support for the Switch build (Status Monitor Overlay and forks). */
#ifndef GUNSTARS_SWITCH_SALTYNX_H
#define GUNSTARS_SWITCH_SALTYNX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __SWITCH__
/* Connect to SaltyNX at startup. Does nothing when SaltyNX is not present. */
void gunstars_saltynx_init(void);
/* Call after each presented frame with the displayed width and height. */
void gunstars_saltynx_frame(uint32_t width, uint32_t height);
#endif

#ifdef __cplusplus
}
#endif

#endif
