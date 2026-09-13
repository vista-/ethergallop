#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Sanity check run before the RFC2544 suite proper: sends a small,
 * slow burst of frames and confirms a strict majority come back.
 * This isn't a loss measurement (the real tests cover that) -- it's
 * just confirming a loopback is actually present on the remote DUT
 * port before spending minutes on a full suite that would otherwise
 * report 100% loss on everything.
 */
bool rfc2544_probe_loopback(void);

#ifdef __cplusplus
}
#endif
