// What a controller on the dongle does as its own mouse and keyboard, played into Windows. Over Windows' own
// Bluetooth, Windows does this from the controller's reports; on the dongle nobody else would.
#ifndef JSM_DONGLE_INJECT_H
#define JSM_DONGLE_INJECT_H

#include <stdint.h>

// Agyro's layout (Q36S firmware): keyboard ID 1, media keys ID 3, mouse ID 6 with high resolution wheels.
// Returns 1 if the report was one of these and has been played.
int inject_agyro_report(const uint8_t *report, int len);
// The controller went: lets go of every key and button it held
void inject_release_all(void);
// Whether the controller's wheels report in 1/120 notches (its resolution multiplier, ID 8, is set) or whole notches
void inject_set_hires(int on);

#endif
