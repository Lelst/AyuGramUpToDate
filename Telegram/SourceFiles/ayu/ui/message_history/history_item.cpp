// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/ui/message_history/history_item.h"

#include "api/api_text_entities.h"
#include "ayu/archive/ayu_archive.h"
#include "ayu/archive/ayu_archive_media.h"
#include "ayu/data/entities.h"
#include "ayu/ui/message_history/history_inner.h"
#include "ayu/utils/ayu_mapper.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "core/click_handler_types.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_file_origin.h"
#include "data/data_forum_topic.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/view/history_view_element.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "ui/text/text_utilities.h"
#include "ui/basic_click_handlers.h"

#include <cstdlib>

namespace MessageHistory {

OwnedItem::OwnedItem(std::nullptr_t) {
}

OwnedItem::OwnedItem(
	not_null<HistoryView::ElementDelegate*> delegate,
	not_null<HistoryItem*> data)
: _data(data)
, _view(_data->createView(delegate)) {
}

OwnedItem::OwnedItem(OwnedItem &&other)
: _data(base::take(other._data))
, _view(base::take(other._view)) {
}

OwnedItem &OwnedItem::operator=(OwnedItem &&other) {
	if (this != &other) {
		// destroy() fires itemRemoved, so members must be updated first.
		const auto old = base::take(_data);
		_data = base::take(other._data);
		_view = base::take(other._view);
		if (old) {
			old->destroy();
		}
	}
	return *this;
}

OwnedItem::~OwnedItem() {
	clearView();
	if (_data) {
		_data->destroy();
	}
}

void OwnedItem::refreshView(
	not_null<HistoryView::ElementDelegate*> delegate) {
	_view = _data->createView(delegate);
}

void OwnedItem::clearView() {
	_view = nullptr;
}

void GenerateItems(
	not_null<HistoryView::ElementDelegate*> delegate,
	not_null<History*> history,
	const AyuMessageBase &message,
	Fn<void(OwnedItem item, TimeId sentDate, MsgId)> callback,
	const std::optional<QString> &compareNewerText) {
	const auto owner = &history->owner();
	const auto from = [&]() -> PeerData* {
		if (!message.fromId) {
			return nullptr;
		}
		const auto bare = uint64(std::abs(message.fromId));
		if (message.fromId < 0) {
			if (const auto channel = owner->channelLoaded(ChannelId(bare))) {
				return channel;
			}
			return owner->chatLoaded(ChatId(bare));
		}
		if (const auto user = owner->userLoaded(UserId(bare))) {
			return user;
		} else if (const auto channel = owner->channelLoaded(ChannelId(bare))) {
			return channel;
		}
		return owner->chatLoaded(ChatId(bare));
	}();
	const auto date = message.entityCreateDate;
	const auto addPart = [&](
			not_null<HistoryItem*> item,
			TimeId sentDate = 0,
			MsgId realId = MsgId()) {
		return callback(OwnedItem(delegate, item), sentDate, realId);
	};

	const auto makeSimpleTextMessage = [&](TextWithEntities &&text) {
		auto flags = MessageFlags(MessageFlag::AdminLogEntry);
		if (from) {
			flags |= MessageFlag::HasFromId;
		} else {
			flags |= MessageFlag::HasPostAuthor;
		}
		if (!message.postAuthor.empty()) {
			flags |= MessageFlag::HasPostAuthor;
		}
		const auto postAuthor = !message.postAuthor.empty()
			? QString::fromStdString(message.postAuthor)
			: from
			? QString()
			: [&] {
				auto title = AyuArchive::getPeerTitle(
					message.userId,
					message.fromId);
				if (title.isEmpty() && message.fromId > 0) {
					title = AyuArchive::getPeerTitle(
						message.userId,
						-message.fromId);
				}
				return !title.isEmpty()
					? title
					: u"unknown user: %1"_q.arg(message.fromId);
			}();
		return history->makeMessage({
			.id = history->nextNonHistoryEntryId(),
			.flags = flags,
			.from = from ? from->id : PeerId(),
			.date = date,
			.postAuthor = postAuthor,
		}, std::move(text), MTP_messageMediaEmpty());
	};

	const auto sentDate = (message.date != date) ? TimeId(message.date) : 0;
	const auto addSimpleTextMessage = [&](TextWithEntities &&text) {
		addPart(makeSimpleTextMessage(std::move(text)), sentDate);
	};

	auto textAndEntities = tr::marked(QString::fromStdString(message.text));
	const auto entities = AyuMapper::deserializeTextWithEntities(
		message.textEntities);
	textAndEntities.entities = Api::EntitiesFromMTP(
		&history->session(),
		entities.v);
	if (compareNewerText.has_value()) {
		textAndEntities = AyuArchiveMedia::buildEditDiffText(
			textAndEntities,
			compareNewerText);
	}
	if (const auto mediaItem = AyuArchiveMedia::buildArchivedHistoryItem(
			history,
			message,
			from,
			date,
			textAndEntities)) {
		addPart(mediaItem, sentDate);
		return;
	}
	addSimpleTextMessage(std::move(textAndEntities));
}

} // namespace MessageHistory
