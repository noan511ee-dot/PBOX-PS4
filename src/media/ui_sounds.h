// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace xc::media {

enum class UiSound { Navigate, Confirm };

// Play a short original console-style cue over the open shared output queue.
// It is intentionally used only while the app is showing menus, never in-game.
void playUiSound(UiSound sound);

}  // namespace xc::media
