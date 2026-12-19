// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#pragma once

#include "ayu/data/entities.h"
#include "data/data_msg_id.h"

#include <optional>
#include <vector>

class History;
class HistoryItem;
class MTPDmessage;
class PeerData;
struct TextWithEntities;

namespace AyuArchiveMedia {

void captureItemMedia(
	ID recordId,
	uint64 generation,
	not_null<HistoryItem*> item,
	bool forceCloudDownload);

void cancelForDialog(ID userId, ID dialogId);
void cancelAll();

[[nodiscard]] HistoryItem *buildArchivedHistoryItem(
	not_null<History*> history,
	const AyuMessageBase &message,
	PeerData *from,
	TimeId date,
	TextWithEntities &textAndEntities);

void injectArchivedMessagesIntoSlice(
	not_null<History*> history,
	std::vector<MsgId> &messageIds,
	MsgRange noSkipRange,
	std::optional<int> &fullCount);

[[nodiscard]] bool hasRestorableExpiredMedia(not_null<HistoryItem*> item);
void restoreExpiredMedia(
	not_null<HistoryItem*> item,
	const MTPDmessage &data);

[[nodiscard]] TextWithEntities buildEditDiffText(
	const TextWithEntities &oldText,
	const QString &newerText);

} // namespace AyuArchiveMedia
