/*
This file is part of DeltaGram Desktop, based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

namespace Window {
class SessionController;
} // namespace Window

namespace DeltaGram::Music {

// Opens (or raises) the full-screen DeltaGram music player over the
// window body of the given controller.
void ShowFullPlayer(not_null<Window::SessionController*> controller);

// Closes the full-screen player if it is shown.
void HideFullPlayer();

} // namespace DeltaGram::Music
