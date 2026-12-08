/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#ifndef GUAC_IPMI_ARGV_H
#define GUAC_IPMI_ARGV_H

#include "settings.h"

#include <guacamole/argv.h>
#include <guacamole/user.h>

#include <stdbool.h>

/**
 * The name of the parameter that specifies/updates the color scheme used by
 * the terminal emulator.
 */
#define GUAC_IPMI_ARGV_COLOR_SCHEME "color-scheme"

/**
 * The name of the parameter that specifies/updates the name of the font used
 * by the terminal emulator.
 */
#define GUAC_IPMI_ARGV_FONT_NAME "font-name"

/**
 * The name of the parameter that specifies/updates the font size used by the
 * terminal emulator.
 */
#define GUAC_IPMI_ARGV_FONT_SIZE "font-size"

/**
 * The name of the parameter which specifies the boot device override. Setting
 * it applies the override; an empty value (or "none") means no override.
 */
#define GUAC_IPMI_ARGV_BOOT_DEVICE "boot-device"

/**
 * The name of the parameter which specifies whether boot device overrides
 * persist across boots ("true") or apply to the next boot only.
 */
#define GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT "boot-device-persistent"

/**
 * The name of the parameter which specifies the interval, in seconds, the
 * chassis identify LED is turned on for.
 */
#define GUAC_IPMI_ARGV_IDENTIFY_INTERVAL "identify-interval"

/**
 * Handles a received argument value from a Guacamole "argv" instruction,
 * updating the given connection parameter.
 */
guac_argv_callback guac_ipmi_argv_callback;

/**
 * The name of the argument through which a missing username is prompted for.
 */
#define GUAC_IPMI_ARGV_USERNAME "username"

/**
 * The name of the argument through which a missing password is prompted for.
 */
#define GUAC_IPMI_ARGV_PASSWORD "password"

/**
 * Handles a username or password received in answer to a "required"
 * instruction, storing it in the owner's settings. Values from any user other
 * than the owner are refused.
 */
guac_argv_callback guac_ipmi_argv_credential_callback;

/**
 * Returns whether a user having the given settings may see and change the
 * given argument while the connection is running. The arguments which change
 * the chassis (boot-device, boot-device-persistent and identify-interval) are
 * withheld from users for whom chassis control is disabled; every other
 * argument is permitted.
 *
 * @param settings
 *     The settings of the user.
 *
 * @param name
 *     The name of the argument.
 *
 * @return
 *     true if the user may see and change the argument, false otherwise.
 */
bool guac_ipmi_argv_is_permitted(const guac_ipmi_settings* settings,
        const char* name);

/**
 * Handles an inbound "argv" stream, refusing it for any argument the user
 * may not change (see guac_ipmi_argv_is_permitted()), and otherwise
 * deferring to guac_argv_handler(). The Guacamole webapp treats a refused
 * stream as an argument which cannot be edited, so such an argument stays
 * out of the user's menu even when another user's change to it is echoed.
 */
guac_user_argv_handler guac_ipmi_argv_handler;

/**
 * Sends the current values of all non-sensitive parameters which may be set
 * while the connection is running, and which the given user may see, to the
 * given user. Note that the user receiving these values will not necessarily
 * be able to set new values themselves if their connection is read-only.
 * This function can be used as the callback for guac_client_foreach_user(),
 * guac_client_foreach_pending_user() and guac_client_for_owner().
 *
 * @param user
 *     The user that should receive the values of all non-sensitive parameters
 *     which may be set while the connection is running.
 *
 * @param data
 *     Unused.
 *
 * @return
 *     Always NULL.
 */
void* guac_ipmi_send_current_argv(guac_user* user, void* data);

#endif
