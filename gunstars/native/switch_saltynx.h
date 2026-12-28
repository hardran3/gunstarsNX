/* SaltyNX support for the Switch build: FPS for Status Monitor Overlay and forks, and the
 * handheld/docked mode chosen in the ReverseNX-RT overlay. */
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
/* The docked flag to obey: the real mode, unless ReverseNX-RT chose a fake one. */
int gunstars_saltynx_docked(int real_docked);
/* Unmap and close the SaltyNX shared page at exit. Safe to call more than once. */
void gunstars_saltynx_shutdown(void);
#endif

#ifdef __cplusplus
}
#endif

#endif
