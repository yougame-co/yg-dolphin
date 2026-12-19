// The fork's choice of display while its own search continues.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/Chat.h"
#include "OmcKitSession.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace OmcKit::PPOM
{
inline void ShowNotice(OmcKitFind::Result kind, const std::string& text)
{
  if (kind == OmcKitFind::OMC_PEER_LEFT)
    OSD::AddMessage(text, 5000, OSD::Color::RED);
  else if (kind == OmcKitFind::OMC_MATCH_ENDED)
    Online::Chat::AddNotice(text);
}
}  // namespace OmcKit::PPOM
