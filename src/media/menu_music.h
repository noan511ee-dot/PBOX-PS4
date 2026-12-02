// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#pragma once

namespace xc::media {

// Starts or stops the PBOX menu soundtrack. It never owns/stops the shared
// audio output device; the stream/menu coordinator owns that lifecycle.
void menuMusicSetEnabled(bool enabled);

}  // namespace xc::media
