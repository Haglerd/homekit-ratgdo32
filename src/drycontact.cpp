/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Copyright (c) 2023-25 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 * Contributions acknowledged from
 * Thomas Hagan... https://github.com/tlhagan
 *
 */

#if defined(ESP8266) || !defined(USE_GDOLIB)
// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "drycontact.h"

// Logger tag
static const char *TAG = "ratgdo-drycontact";

static bool drycontact_setup_done = false;

// Define OneButton objects for open/close pins
OneButton buttonOpen(DRY_CONTACT_OPEN_PIN, true, true); // Active low, with internal pull-up
OneButton buttonClose(DRY_CONTACT_CLOSE_PIN, true, true);
OneButton buttonLight(DRY_CONTACT_LIGHT_PIN, true, true);
bool dryContactDoorOpen = false;
bool dryContactDoorClose = false;
bool dryContactLightToggle = false;
bool previousDryContactDoorOpen = false;
bool previousDryContactDoorClose = false;
bool previousDryContactLightToggle = false;

/*************************** DRY CONTACT CONTROL OF DOOR ***************************/
// OneButton press / long-press-stop callback body for every dry-contact input:
// set or clear the input's flag and log "<input> switch pressed|released".
static void dry_contact_edge(bool &flag, bool pressed, const char *input)
{
    flag = pressed;
    ESP_LOGI(TAG, "%s switch %s", input, pressed ? "pressed" : "released");
}

void setup_drycontact()
{
    if (drycontact_setup_done)
        return;

    ESP_LOGI(TAG, "=== Setting up dry contact protocol");

    if (doorControlType == 0)
        doorControlType = userConfig->getGDOSecurityType();

    pinMode(DRY_CONTACT_OPEN_PIN, INPUT_PULLUP);
    pinMode(DRY_CONTACT_CLOSE_PIN, INPUT_PULLUP);
    pinMode(DRY_CONTACT_LIGHT_PIN, INPUT_PULLUP);

    buttonOpen.setDebounceMs(userConfig->getDCDebounceDuration());
    buttonClose.setDebounceMs(userConfig->getDCDebounceDuration());
    buttonLight.setDebounceMs(userConfig->getDCDebounceDuration());

    // Attach OneButton handlers
    buttonOpen.attachPress([]() { dry_contact_edge(dryContactDoorOpen, true, "Open"); });
    buttonClose.attachPress([]() { dry_contact_edge(dryContactDoorClose, true, "Close"); });
    buttonLight.attachPress([]() { dry_contact_edge(dryContactLightToggle, true, "Light Toggle"); });
    buttonOpen.attachLongPressStop([]() { dry_contact_edge(dryContactDoorOpen, false, "Open"); });
    buttonClose.attachLongPressStop([]() { dry_contact_edge(dryContactDoorClose, false, "Close"); });
    buttonLight.attachLongPressStop([]() { dry_contact_edge(dryContactLightToggle, false, "Light Toggle"); });

    drycontact_setup_done = true;
}

void drycontact_loop()
{
    if (!drycontact_setup_done)
        return;

    // Poll OneButton objects
    buttonOpen.tick();
    buttonClose.tick();
    buttonLight.tick();

    if (doorControlType == 3)
    {
        if (dryContactDoorOpen)
        {
            doorState = GarageDoorCurrentState::CURR_OPEN;
        }

        if (dryContactDoorClose)
        {
            doorState = GarageDoorCurrentState::CURR_CLOSED;
        }

        if (!dryContactDoorClose && !dryContactDoorOpen)
        {
            if (previousDryContactDoorClose)
            {
                doorState = GarageDoorCurrentState::CURR_OPENING;
            }
            else if (previousDryContactDoorOpen)
            {
                doorState = GarageDoorCurrentState::CURR_CLOSING;
            }
        }

        previousDryContactDoorOpen = dryContactDoorOpen;
        previousDryContactDoorClose = dryContactDoorClose;
    }
    else if (userConfig->getDCOpenClose())
    {
        // Dry contacts are repurposed as optional door open/close when we
        // are using Sec+ 1.0 or Sec+ 2.0 door control type
        bool bypassTTC = userConfig->getDCBypassTTC();
        if (dryContactDoorOpen && dryContactDoorClose)
        {
            ESP_LOGI(TAG, "Hardwired toggle requested");
            toggle_door(bypassTTC);
            dryContactDoorOpen = false;
            dryContactDoorClose = false;
        }
        else
        {
            if (dryContactDoorOpen)
            {
                open_door();
                dryContactDoorOpen = false;
            }

            if (dryContactDoorClose)
            {
                close_door(bypassTTC);
                dryContactDoorClose = false;
            }
        }

        if (dryContactLightToggle)
        {
            toggle_light();
            dryContactLightToggle = false;
        }
    }
}

#endif // not USE_GDOLIB
