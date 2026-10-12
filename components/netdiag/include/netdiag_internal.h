#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts netdiag's event-driven diagnostic runner: subscribes to
 * connect's link/IP events and runs a full pass (ping to gateway,
 * 1.1.1.1, google.com; TCP connect to google.com:80; STUN loss/RTT
 * probe) every time a DHCPv4 lease is obtained -- never before,
 * since these are all IP-dependent tests. A run already in progress
 * when link drops is not force-aborted (each sub-test has its own
 * bounded timeout and will finish on its own); a new run simply
 * won't start again until GOT_IP fires again after the next LINK_UP.
 *
 * Call once, after connect_start(). Does not block.
 */
extern volatile bool s_link_up; // set/cleared by connect_event_handler
netdiag_captive_status_t netdiag_detect_captive_portal(void);

#ifdef __cplusplus
}
#endif