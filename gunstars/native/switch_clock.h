/* Handheld GPU clock request for the Switch build. Uses the official APM performance
 * configuration: no sysmodule, no overclock. */
#ifndef GUNSTARS_SWITCH_CLOCK_H
#define GUNSTARS_SWITCH_CLOCK_H

/* Ask for the higher handheld GPU clock (460.8 MHz, or 384 MHz if refused) when
 * high is not 0; put the startup configuration back when high is 0. */
void gunstars_clock_set(int high);
/* Put the startup handheld configuration back at exit. Safe to call more than once. */
void gunstars_clock_shutdown(void);

#endif
