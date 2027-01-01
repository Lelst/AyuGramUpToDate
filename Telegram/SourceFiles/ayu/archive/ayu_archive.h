// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#pragma once

#include "ayu/data/entities.h"
#include "data/data_msg_id.h"

#include <QByteArray>
#include <QString>
#include <rpl/producer.h>

#include <optional>
#include <vector>

class HistoryItem;
class PeerData;
struct HistoryMessageEdition;

namespace Main {
class Session;
} // namespace Main

namespace AyuArchive {

enum class EntryKind : int {
	Deleted = 0,
	ViewOnce = 1,
	Edited = 2,
};

enum class MediaKind : int {
	None = 0,
	Photo = 1,
	Video = 2,
	Voice = 3,
	VideoNote = 4,
	Animation = 5,
	Sticker = 6,
	Audio = 7,
	Document = 8,
};

struct MediaMeta {
	MediaKind kind = MediaKind::None;
	QString fileName;
	QString mimeType;
	int width = 0;
	int height = 0;
	int64 durationMs = 0;
	int64 size = 0;
	int ttlSeconds = 0;
	bool isViewOnce = false;
	QString stickerAlt;
	QString songTitle;
	QString songPerformer;
	QByteArray waveform5bit;
};

struct PeerSummary {
	ID userId = 0;
	ID dialogId = 0;
	int peerType = 0; // 0 = user, 1 = chat, 2 = channel, 3 = megagroup
	QString title;
	QString username;
	int deletedCount = 0;
	int viewOnceCount = 0;
	int editedCount = 0;
	int mediaCount = 0;
	int64 totalBytes = 0;
	int lastDate = 0;
};

struct ArchiveStats {
	int peerCount = 0;
	int messageCount = 0;
	int mediaCount = 0;
	int64 totalBytes = 0;
};

struct ChatEditRecord {
	AyuMessageBase message;
	QString nextEditText;
	QString deletedFallbackText;
};

void initialize();
void shutdown();

[[nodiscard]] QString rootPath();
[[nodiscard]] QString absolutePath(const QString &relativePath);
[[nodiscard]] QString mediaDirectory(ID userId, ID dialogId);
[[nodiscard]] QString relativeMediaPath(
	ID userId,
	ID dialogId,
	const QString &fileName);

[[nodiscard]] uint64 generation();
[[nodiscard]] uint64 syntheticMediaId(ID recordId);
[[nodiscard]] rpl::producer<> changes();

[[nodiscard]] std::vector<char> SerializeMediaMeta(const MediaMeta &meta);
[[nodiscard]] MediaMeta DeserializeMediaMeta(const std::vector<char> &data);
[[nodiscard]] MediaMeta ExtractMediaMeta(not_null<HistoryItem*> item);

[[nodiscard]] bool shouldSaveEdit(
	not_null<HistoryItem*> existing,
	const HistoryMessageEdition &edit);

[[nodiscard]] bool isPeerArchiveAllowed(not_null<PeerData*> peer);

void archiveDeletedMessage(not_null<HistoryItem*> item);
void archiveDeletedMessages(const std::vector<not_null<HistoryItem*>> &items);
void archiveTtlMedia(not_null<HistoryItem*> item);
void archiveEditedMessage(not_null<HistoryItem*> item);

void cacheMessageSnapshot(not_null<HistoryItem*> item);
void flushCachedSnapshots();

void promoteCachedNonChannelMessages(
	not_null<Main::Session*> session,
	const std::vector<MsgId> &messageIds);
void promoteCachedChannelMessages(
	not_null<Main::Session*> session,
	ID dialogId,
	const std::vector<MsgId> &messageIds);
void promoteCachedUpTill(
	not_null<Main::Session*> session,
	ID dialogId,
	MsgId availableMinId);
void promoteMissingCachedInRange(
	not_null<Main::Session*> session,
	PeerId peerId,
	ID dialogId,
	ID minMsgId,
	ID maxMsgId,
	const std::vector<MsgId> &liveIds);
void removeFalseDeletedForLiveIds(
	ID userId,
	ID dialogId,
	const std::vector<MsgId> &liveIds);
void discardCachedMessages(
	ID userId,
	ID dialogId,
	const std::vector<MsgId> &messageIds);
void discardCachedMessagesByDates(
	ID userId,
	ID dialogId,
	int minDate,
	int maxDate);
void discardCachedDialog(ID userId, ID dialogId);

[[nodiscard]] QString getPeerTitle(ID userId, ID dialogId);

void updateMediaPaths(
	ID recordId,
	uint64 expectedGeneration,
	const QString &mediaRelPath,
	int64 mediaSize,
	const QString &thumbRelPath);

[[nodiscard]] std::vector<AyuMessageBase> getDeletedMessages(
	ID userId,
	ID dialogId,
	ID topicId,
	ID minId,
	ID maxId,
	int totalLimit,
	const std::string &searchQuery = std::string());
[[nodiscard]] std::vector<AyuMessageBase> getDeletedMessagesInRange(
	ID userId,
	ID dialogId,
	ID minMsgId,
	ID maxMsgId,
	ID topicId = 0,
	ID sublistPeerId = 0);
[[nodiscard]] int countDeletedMessages(
	ID userId,
	ID dialogId,
	ID topicId = 0,
	ID sublistPeerId = 0);
[[nodiscard]] std::optional<AyuMessageBase> getArchivedMessage(
	ID userId,
	ID dialogId,
	ID messageId);
[[nodiscard]] QString getArchivedMediaAbsolutePath(
	ID userId,
	ID dialogId,
	ID messageId);
[[nodiscard]] QString getArchivedMediaAbsolutePathByFakeId(ID fakeId);
[[nodiscard]] std::vector<AyuMessageBase> getEditedMessages(
	ID userId,
	ID dialogId,
	ID messageId,
	ID minId,
	ID maxId,
	int totalLimit);
[[nodiscard]] std::vector<ChatEditRecord> getChatEditedMessages(
	ID userId,
	ID dialogId,
	ID topicId,
	ID minId,
	ID maxId,
	int totalLimit,
	const std::string &searchQuery = std::string());

[[nodiscard]] bool mayHaveDeletedMessages(ID userId, ID dialogId);
[[nodiscard]] bool hasDeletedMessages(ID userId, ID dialogId, ID topicId);
[[nodiscard]] bool hasRevisions(ID userId, ID dialogId, ID messageId);

[[nodiscard]] std::vector<PeerSummary> getPeerSummaries(ID userId);
[[nodiscard]] ArchiveStats getStats(std::optional<ID> userId = std::nullopt);

void removeDeletedMessage(ID userId, ID dialogId, ID messageId);
void removeEditedMessage(ID fakeId);
void clearDeletedMessages(ID userId, ID dialogId, ID topicId);
void clearDialogArchive(ID userId, ID dialogId);
void clearAll();

} // namespace AyuArchive
