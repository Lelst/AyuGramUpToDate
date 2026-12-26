// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#pragma once

#include "ayu/data/entities.h"
#include "base/basic_types.h"

#include <QString>
#include <rpl/producer.h>

#include <optional>
#include <vector>

class HistoryItem;
class PeerData;
struct TextWithEntities;

namespace Window {
class SessionController;
} // namespace Window

namespace AyuLocalExtras {

struct BookmarkEntry {
	ID id = 0;
	ID userId = 0;
	ID dialogId = 0;
	int peerType = 0;
	QString peerTitle;
	ID topicId = 0;
	int messageId = 0;
	int msgDate = 0;
	QString preview;
	int createdAt = 0;
};

struct FavedStickerOrigin {
	uint64 documentId = 0;
	uint64 setId = 0;
	uint64 setAccessHash = 0;
	bool onServer = false;
};

void initialize();
void shutdown();

[[nodiscard]] QString getPeerNote(ID userId, ID dialogId);
bool setPeerNote(ID userId, ID dialogId, const QString &note);
[[nodiscard]] rpl::producer<TextWithEntities> PeerNoteValue(
	not_null<PeerData*> peer);
void ShowPeerNoteBox(
	not_null<Window::SessionController*> controller,
	not_null<PeerData*> peer);

[[nodiscard]] bool isBookmarked(not_null<HistoryItem*> item);
[[nodiscard]] std::optional<bool> toggleBookmark(not_null<HistoryItem*> item);
[[nodiscard]] std::vector<BookmarkEntry> getBookmarks(
	ID userId,
	const QString &searchQuery = QString());
void removeBookmark(ID bookmarkId);
void clearBookmarks(ID userId);
void ShowBookmarksBox(not_null<Window::SessionController*> controller);

[[nodiscard]] std::vector<FavedStickerOrigin> getFavedStickerOrigins(ID userId);
void syncFavedStickerOrigins(
	ID userId,
	const std::vector<FavedStickerOrigin> &origins);

[[nodiscard]] QString CleanTrackingUrl(const QString &url);

} // namespace AyuLocalExtras
