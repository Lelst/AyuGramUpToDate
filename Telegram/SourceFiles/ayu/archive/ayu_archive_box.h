// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include <rpl/producer.h>

namespace Main {
class Session;
} // namespace Main

namespace Window {
class SessionController;
} // namespace Window

namespace AyuArchive {

void ShowClearAllArchiveBox(not_null<Window::SessionController*> controller);
void ShowClearArchiveByPeerBox(not_null<Window::SessionController*> controller);

[[nodiscard]] rpl::producer<QString> ArchiveSummaryLabel(
	not_null<Main::Session*> session);

} // namespace AyuArchive
