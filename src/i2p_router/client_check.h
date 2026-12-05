// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] Who is at the other end of a connection to the SAM bridge. The bridge has no password, and any
// program of any user on this computer could otherwise use it (and with it the I2P identities OctoMX
// makes there): only the program that started octomx-i2p, its parent, is let in.
#pragma once

#include <cstdint>

namespace clientcheck {
// The connection from 127.0.0.1:clientPort to 127.0.0.1:samPort belongs to our parent process. Both ends
// must be exactly 127.0.0.1 (another loopback address with the same port is somebody else). Anything the
// system does not tell counts as "no".
bool fromParent(uint16_t clientPort, uint16_t samPort);
} // namespace clientcheck
