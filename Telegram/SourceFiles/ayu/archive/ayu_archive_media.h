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
#include <string>
#include <vector>

class History;
class HistoryItem;
class MTPDmessage;
class PeerData;
struct TextWithEntities;

namespace AyuArchive {
struct MediaMeta;
} // namespace AyuArchive

namespace Data {
enum class LoadDirection : char;
} // namespace Data

namespace Main {
class Session;
} // namespace Main

namespace AyuArchiveMedia {

void captureItemMedia(
	ID recordId,
	uint64 generation,
	not_null<HistoryItem*> item,
	bool forceCloudDownload);

[[nodiscard]] std::string extractMediaCacheJson(not_null<HistoryItem*> item);

void captureFromCachedMeta(
	ID recordId,
	uint64 generation,
	not_null<Main::Session*> session,
	ID dialogId,
	const AyuArchive::MediaMeta &meta,
	const std::string &mediaCacheJson);

void cancelForSession(ID userId);
void cancelForDialog(ID userId, ID dialogId);
void cancelForRecord(ID recordId);
void cancelAll();

[[nodiscard]] HistoryItem *buildArchivedHistoryItem(
	not_null<History*> history,
	const AyuMessageBase &message,
	PeerData *from,
	TimeId date,
	TextWithEntities &textAndEntities);

void injectArchivedMessagesIntoInitialSlice(
	not_null<History*> history,
	std::vector<MsgId> &messageIds,
	MsgRange range);

void injectArchivedMessagesIntoSlice(
	not_null<History*> history,
	const MTPmessages_Messages &result,
	MsgId messageId,
	Data::LoadDirection direction,
	std::vector<MsgId> &messageIds,
	MsgRange &noSkipRange,
	int &fullCount);

int injectArchivedMessagesIntoDescendingList(
	not_null<History*> history,
	std::vector<MsgId> &list,
	ID minMsgId,
	ID maxMsgId,
	ID topicId = 0,
	ID sublistPeerId = 0);

[[nodiscard]] bool hasRestorableExpiredMedia(not_null<HistoryItem*> item);
void restoreExpiredMedia(
	not_null<HistoryItem*> item,
	const MTPDmessage &data);

[[nodiscard]] TextWithEntities buildEditDiffText(
	const TextWithEntities &oldText,
	const std::optional<QString> &newerText);

} // namespace AyuArchiveMedia
