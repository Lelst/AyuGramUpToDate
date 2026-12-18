// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/data/messages_storage.h"

#include "ayu/archive/ayu_archive.h"
#include "ayu/utils/telegram_helpers.h"
#include "data/data_peer.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"

namespace AyuMessages {
namespace {

[[nodiscard]] ID SessionUserId(not_null<Main::Session*> session) {
	return ID(session->userId().bare & PeerId::kChatTypeMask);
}

} // namespace

void addEditedMessage(not_null<HistoryItem*> item) {
	AyuArchive::archiveEditedMessage(item);
}

std::vector<AyuMessageBase> getEditedMessages(
		not_null<HistoryItem*> item,
		ID minId,
		ID maxId,
		int totalLimit) {
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	const auto msgId = item->id.bare;

	return AyuArchive::getEditedMessages(
		userId,
		dialogId,
		msgId,
		minId,
		maxId,
		totalLimit);
}

bool hasRevisions(not_null<HistoryItem*> item) {
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	const auto msgId = item->id.bare;

	return AyuArchive::hasRevisions(userId, dialogId, msgId);
}

void removeEditedMessage(ID fakeId) {
	AyuArchive::removeEditedMessage(fakeId);
}

void addDeletedMessage(not_null<HistoryItem*> item) {
	AyuArchive::archiveDeletedMessage(item);
}

std::vector<AyuMessageBase> getDeletedMessages(
		not_null<PeerData*> peer,
		ID topicId,
		ID minId,
		ID maxId,
		int totalLimit,
		const QString &searchQuery) {
	const auto userId = SessionUserId(&peer->session());
	return AyuArchive::getDeletedMessages(
		userId,
		getDialogIdFromPeer(peer),
		topicId,
		minId,
		maxId,
		totalLimit,
		searchQuery.toStdString());
}

bool hasDeletedMessages(not_null<PeerData*> peer, ID topicId) {
	const auto userId = SessionUserId(&peer->session());
	return AyuArchive::hasDeletedMessages(
		userId,
		getDialogIdFromPeer(peer),
		topicId);
}

void removeDeletedMessage(not_null<HistoryItem*> item) {
	removeDeletedMessage(item->history()->peer, item->id.bare);
}

void removeDeletedMessage(not_null<PeerData*> peer, ID messageId) {
	const auto userId = SessionUserId(&peer->session());
	AyuArchive::removeDeletedMessage(
		userId,
		getDialogIdFromPeer(peer),
		messageId);
}

void clearDeletedMessages(not_null<PeerData*> peer, ID topicId) {
	const auto userId = SessionUserId(&peer->session());
	AyuArchive::clearDeletedMessages(
		userId,
		getDialogIdFromPeer(peer),
		topicId);
}

} // namespace AyuMessages
