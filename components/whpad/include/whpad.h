/* whpad - BLE HID (HOGP) gamepad host for the WHM panels.
 * Native BLE pads (Xbox Series w/ current fw, 8BitDo, Stadia,
 * generic HOGP) pair to a panel and drive the walker spine.
 * The DualSense speaks BT Classic only - on S3 silicon it rides
 * the R2 web page's Gamepad API instead. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef void (*whpad_inject_fn)(uint8_t act);
void whpad_set_inject(whpad_inject_fn fn);
int  whpad_pair(int secs);            /* scan+connect window */
void whpad_forget(void);              /* drop conn + bond */
void whpad_status(char *out, int cap);
