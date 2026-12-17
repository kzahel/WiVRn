/*
 * WiVRn VR streaming
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

// In-process WiVRn runtime (Monado built with XRT_FEATURE_SERVICE=OFF).
//
// The OpenXR runtime library itself owns everything the wivrn-server
// executable owns in the out-of-process design: the control datagram pair
// (wivrn_ipc_socket_monado) and its drain thread, the TCP listener for the
// headset, pairing / encryption state and the initial handshake. There is no
// Monado IPC server: the application is the only client.
//
// Lifecycle:
// - xrCreateInstance -> xrt_instance_create: binds TCP <port> (default 9757)
//   and starts accepting a headset in the background.
// - xrGetSystem -> is_system_available: waits up to WIVRN_CONNECT_TIMEOUT_S
//   seconds (unset or negative: forever; 0: do not wait) for the handshake,
//   then reports XR_ERROR_FORM_FACTOR_UNAVAILABLE if no headset is connected.
//   A fatal listener error is terminal: waiters wake up and every later
//   xrGetSystem reports XR_ERROR_FORM_FACTOR_UNAVAILABLE immediately.
// - create_system: builds the WiVRn session (compositor, Vulkan Video
//   encoders, devices) on the accepted connection.
//
// Environment:
// - WIVRN_CONNECT_TIMEOUT_S: see above.
// - WIVRN_PAIRING_PIN=NNNNNN: enable pairing with this fixed PIN.
// - WIVRN_PAIRING=1: enable pairing with a random PIN (logged) even when
//   headsets are already known. Pairing is always enabled when no headset is
//   known yet.
// - WIVRN_NO_ENCRYPT=1: disable encryption and pairing (debug only).
// - WIVRN_CONFIG: path to an alternative config.json.

#include <string>

namespace wivrn::inproc
{
// Application name passed to xrCreateInstance, for the headset app list.
const std::string & application_name();
} // namespace wivrn::inproc
