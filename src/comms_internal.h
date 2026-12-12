/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Licensed under terms of the GPL-3.0 License.
 *
 * State shared by comms.cpp and comms_auto_close.cpp only. Before the split
 * (issue #168) these were file-scope statics of comms.cpp; each is still
 * defined exactly once, in the file named below.
 */
#pragma once

#include <Ticker.h>

// Defined in comms.cpp
extern Ticker autoCloseTicker;

// Defined in comms_auto_close.cpp. Written by update_door_state() in
// comms.cpp when the door opens or leaves Open; read by checkAutoClose().
extern volatile uint32_t doorOpenedAtMillis;
extern volatile bool autoCloseFiredThisCycle;
