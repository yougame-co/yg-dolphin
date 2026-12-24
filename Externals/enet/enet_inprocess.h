// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <enet/enet.h>

namespace ENetInProcess
{
// Only these two factories create in-process endpoints. The address is an ENet peer
// identity, never passed to the OS. Port zero chooses a free port in this process.
ENetAddress Address(enet_uint16 port);
ENetHost* CreateHost(enet_uint16 port, size_t peers, size_t channels);
ENetSocket CreateSocket(ENetAddress* bound);
bool IsSocket(ENetSocket socket);
void Wakeup(ENetSocket socket);
}  // namespace ENetInProcess
