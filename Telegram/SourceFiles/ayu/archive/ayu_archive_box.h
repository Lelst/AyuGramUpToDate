// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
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
