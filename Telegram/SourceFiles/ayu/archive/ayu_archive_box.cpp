// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#include "ayu/archive/ayu_archive_box.h"

#include "ayu/archive/ayu_archive.h"
#include "ayu/ui/message_history/history_section.h"
#include "ayu/utils/telegram_helpers.h"
#include "boxes/peer_list_box.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "lang_auto.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "ui/boxes/confirm_box.h"
#include "ui/effects/ripple_animation.h"
#include "ui/empty_userpic.h"
#include "ui/text/format_values.h"
#include "ui/text/text_entity.h"
#include "ui/userpic_view.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/wrap/padding_wrap.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_styles.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_widgets.h"

#include <QtGui/QPainter>

#include <cstdlib>
#include <map>
#include <memory>

namespace AyuArchive {
namespace {

[[nodiscard]] ID SessionUserId(not_null<Main::Session*> session) {
	return ID(session->userId().bare & PeerId::kChatTypeMask);
}

[[nodiscard]] PeerData *ResolvePeerForDialog(
		not_null<Main::Session*> session,
		ID dialogId,
		int peerType,
		bool followMigration = false) {
	const auto bare = uint64(std::abs(dialogId));
	if (peerType == 2 || peerType == 3) {
		return session->data().channelLoaded(ChannelId(bare));
	}
	if (peerType == 1) {
		const auto chat = session->data().chatLoaded(ChatId(bare));
		if (chat && followMigration) {
			return chat->migrateToOrMe();
		}
		return chat;
	}
	if (dialogId >= 0) {
		return session->data().userLoaded(UserId(bare));
	}
	if (const auto channel = session->data().channelLoaded(ChannelId(bare))) {
		return channel;
	}
	return session->data().chatLoaded(ChatId(bare));
}

[[nodiscard]] QString FallbackTitle(const PeerSummary &summary) {
	if (!summary.title.isEmpty()) {
		return summary.title;
	}
	if (!summary.username.isEmpty()) {
		return u"@"_q + summary.username;
	}
	return u"ID: %1"_q.arg(std::abs(summary.dialogId));
}

[[nodiscard]] not_null<PeerData*> ResolveOrCreatePeerForSummary(
		not_null<Main::Session*> session,
		const PeerSummary &summary) {
	if (const auto loaded = ResolvePeerForDialog(
			session,
			summary.dialogId,
			summary.peerType)) {
		return loaded;
	}
	const auto bare = uint64(std::abs(summary.dialogId));
	if (summary.peerType == 2 || summary.peerType == 3) {
		return session->data().channel(ChannelId(bare));
	}
	if (summary.peerType == 1) {
		return session->data().chat(ChatId(bare));
	}
	if (summary.dialogId < 0) {
		return session->data().channel(ChannelId(bare));
	}
	return session->data().user(UserId(bare));
}

void OpenArchivedChatHistory(
		not_null<Window::SessionController*> controller,
		const PeerSummary &summary) {
	const auto peer = ResolveOrCreatePeerForSummary(
		&controller->session(),
		summary);
	const auto fallbackTitle = FallbackTitle(summary);
	controller->hideLayer();
	controller->showSection(std::make_shared<MessageHistory::SectionMemento>(
		peer,
		FullMsgId(),
		ID(0),
		fallbackTitle));
}

[[nodiscard]] QString FormatPeerStatus(const PeerSummary &summary) {
	auto parts = QStringList();
	if (summary.deletedCount > 0) {
		parts.push_back(tr::ayu_ArchiveDeletedCount(
			tr::now,
			lt_count,
			summary.deletedCount));
	}
	if (summary.viewOnceCount > 0) {
		parts.push_back(tr::ayu_ArchiveViewOnceCount(
			tr::now,
			lt_count,
			summary.viewOnceCount));
	}
	if (summary.editedCount > 0) {
		parts.push_back(tr::ayu_ArchiveEditedCount(
			tr::now,
			lt_count,
			summary.editedCount));
	}
	if (summary.totalBytes > 0) {
		parts.push_back(Ui::FormatSizeText(summary.totalBytes));
	}
	return parts.join(u" · "_q);
}

void DestroyDeletedMessagesInAccount(not_null<Main::Session*> session) {
	const auto &data = session->data();
	auto histories = std::vector<not_null<History*>>();
	const auto collect = [&](not_null<PeerData*> peer) {
		if (const auto history = data.historyLoaded(peer->id)) {
			histories.push_back(history);
		}
	};
	data.enumerateUsers([&](not_null<UserData*> user) {
		collect(user);
	});
	data.enumerateGroups(collect);
	data.enumerateBroadcasts([&](not_null<ChannelData*> channel) {
		collect(channel);
	});
	for (const auto &history : histories) {
		history->destroyDeletedMessages(0);
	}
}

void DestroyDeletedMessagesInAllAccounts() {
	for (const auto &account : Core::App().domain().orderedAccounts()) {
		if (account->sessionExists()) {
			DestroyDeletedMessagesInAccount(&account->session());
		}
	}
}

// Intentionally never calls PeerListRow::setPeer() so PeerListRow::special()
// stays true, allowing safe negative/arbitrary dialogId row IDs and null-peer
// handling when a peer is not currently loaded in Data::Session.
class ArchivePeerRow final : public PeerListRow {
public:
	ArchivePeerRow(
		not_null<Main::Session*> session,
		const PeerSummary &summary);

	[[nodiscard]] QString generateName() override;
	[[nodiscard]] QString generateShortName() override;
	[[nodiscard]] PaintRoundImageCallback generatePaintUserpicCallback(
		bool forceRound) override;
	[[nodiscard]] auto generateNameFirstLetters() const
		-> const base::flat_set<QChar> & override;
	[[nodiscard]] auto generateNameWords() const
		-> const base::flat_set<QString> & override;
	void preloadUserpic() override;

	[[nodiscard]] PeerData *resolvedPeer() const;
	void refreshUserpic();

	QSize rightActionSize() const override;
	QMargins rightActionMargins() const override;
	void rightActionPaint(
		QPainter &p,
		int x,
		int y,
		int outerWidth,
		bool selected,
		bool actionSelected) override;
	void rightActionAddRipple(
		QPoint point,
		Fn<void()> updateCallback) override;
	void rightActionStopLastRipple() override;

private:
	void fillSearchIndex();

	PeerSummary _summary;
	PeerData *_resolvedPeer = nullptr;
	std::shared_ptr<Ui::PeerUserpicView> _resolvedUserpic;
	QString _displayName;
	base::flat_set<QChar> _nameFirstLetters;
	base::flat_set<QString> _nameWords;
	std::unique_ptr<Ui::RippleAnimation> _actionRipple;

};

ArchivePeerRow::ArchivePeerRow(
	not_null<Main::Session*> session,
	const PeerSummary &summary)
: PeerListRow(PeerListRowId(static_cast<uint64>(summary.dialogId)))
, _summary(summary)
, _resolvedPeer(ResolvePeerForDialog(
	session,
	summary.dialogId,
	summary.peerType,
	true))
, _resolvedUserpic(_resolvedPeer
	? std::make_shared<Ui::PeerUserpicView>()
	: nullptr) {
	_displayName = _resolvedPeer
		? _resolvedPeer->name()
		: FallbackTitle(_summary);
	fillSearchIndex();
	setCustomStatus(FormatPeerStatus(_summary), false);
}

void ArchivePeerRow::fillSearchIndex() {
	if (_resolvedPeer) {
		_nameFirstLetters = _resolvedPeer->nameFirstLetters();
		_nameWords = _resolvedPeer->nameWords();
		return;
	}
	auto toIndex = TextUtilities::RemoveAccents(_displayName);
	if (!_summary.username.isEmpty()) {
		toIndex += u' ' + TextUtilities::RemoveAccents(_summary.username);
	}
	const auto words = TextUtilities::PrepareSearchWords(toIndex);
	for (const auto &word : words) {
		if (!word.isEmpty()) {
			_nameWords.insert(word);
			_nameFirstLetters.insert(word[0]);
		}
	}
}

QString ArchivePeerRow::generateName() {
	return _displayName;
}

QString ArchivePeerRow::generateShortName() {
	return _resolvedPeer ? _resolvedPeer->shortName() : _displayName;
}

void ArchivePeerRow::preloadUserpic() {
	if (_resolvedPeer) {
		_resolvedPeer->loadUserpic();
	}
}

PeerData *ArchivePeerRow::resolvedPeer() const {
	return _resolvedPeer;
}

void ArchivePeerRow::refreshUserpic() {
	if (_resolvedPeer && _resolvedUserpic) {
		*_resolvedUserpic = {};
		_resolvedPeer->loadUserpic();
	}
}

PaintRoundImageCallback ArchivePeerRow::generatePaintUserpicCallback(
		bool forceRound) {
	if (_resolvedPeer) {
		const auto peer = _resolvedPeer;
		peer->loadUserpic();
		if (forceRound && (peer->isForum() || peer->isMonoforum())) {
			return ForceRoundUserpicCallback(peer);
		}
		if (!_resolvedUserpic->cloud && peer->hasUserpic()) {
			*_resolvedUserpic = peer->createUserpicView();
		}
		const auto userpic = _resolvedUserpic;
		return [=](QPainter &p, int x, int y, int outerWidth, int size) {
			peer->paintUserpicLeft(p, *userpic, x, y, outerWidth, size);
		};
	}
	const auto colorIndex = std::abs(_summary.dialogId) % 7;
	const auto title = _displayName;
	return [=](QPainter &p, int x, int y, int outerWidth, int size) {
		auto userpic = Ui::EmptyUserpic(
			Ui::EmptyUserpic::UserpicColor(colorIndex),
			title);
		userpic.paintCircle(p, x, y, outerWidth, size);
	};
}

auto ArchivePeerRow::generateNameFirstLetters() const
-> const base::flat_set<QChar> & {
	return _nameFirstLetters;
}

auto ArchivePeerRow::generateNameWords() const
-> const base::flat_set<QString> & {
	return _nameWords;
}

QSize ArchivePeerRow::rightActionSize() const {
	const auto side = st::ayuArchiveRowActionSize;
	return QSize(side, side);
}

QMargins ArchivePeerRow::rightActionMargins() const {
	const auto size = rightActionSize();
	const auto itemHeight = st::peerListBox.item.height;
	return QMargins(
		0,
		(itemHeight - size.height()) / 2,
		st::ayuArchiveRowActionRight,
		0);
}

void ArchivePeerRow::rightActionPaint(
		QPainter &p,
		int x,
		int y,
		int outerWidth,
		bool selected,
		bool actionSelected) {
	if (_actionRipple) {
		_actionRipple->paint(p, x, y, outerWidth);
		if (_actionRipple->empty()) {
			_actionRipple.reset();
		}
	}
	const auto size = rightActionSize();
	const auto &icon = st::menuIconShowInChat;
	const auto iconX = x + (size.width() - icon.width()) / 2;
	const auto iconY = y + (size.height() - icon.height()) / 2;
	p.save();
	p.setOpacity(actionSelected ? 1. : 0.72);
	icon.paint(p, iconX, iconY, outerWidth);
	p.restore();
}

void ArchivePeerRow::rightActionAddRipple(
		QPoint point,
		Fn<void()> updateCallback) {
	if (!_actionRipple) {
		auto mask = Ui::RippleAnimation::EllipseMask(rightActionSize());
		_actionRipple = std::make_unique<Ui::RippleAnimation>(
			st::defaultRippleAnimation,
			std::move(mask),
			std::move(updateCallback));
	}
	_actionRipple->add(point);
}

void ArchivePeerRow::rightActionStopLastRipple() {
	if (_actionRipple) {
		_actionRipple->lastStop();
	}
}

class ArchivePeersController final
	: public PeerListController
	, public base::has_weak_ptr {
public:
	ArchivePeersController(
		not_null<Window::SessionController*> controller,
		std::vector<PeerSummary> summaries);

	[[nodiscard]] Main::Session &session() const override;
	void prepare() override;
	void rowClicked(not_null<PeerListRow*> row) override;
	void rowRightActionClicked(not_null<PeerListRow*> row) override;
	base::unique_qptr<Ui::PopupMenu> rowContextMenu(
		QWidget *parent,
		not_null<PeerListRow*> row) override;
	[[nodiscard]] bool trackSelectedList() override;

	[[nodiscard]] bool empty() const;
	[[nodiscard]] bool allSelected() const;
	[[nodiscard]] std::vector<PeerListRowId> selectedIds() const;
	[[nodiscard]] rpl::producer<int> selectedCountValue() const;
	[[nodiscard]] rpl::producer<int> visibleCountValue() const;
	[[nodiscard]] rpl::producer<bool> allSelectedValue() const;
	[[nodiscard]] rpl::producer<bool> emptyValue() const;

	void setSearchQuery(const QString &query);
	void toggleSelectAll();
	void deleteSelected(const std::vector<PeerListRowId> &selectedIds);

private:
	[[nodiscard]] bool rowMatchesSearch(not_null<PeerListRow*> row) const;
	[[nodiscard]] auto visibleRows() const
		-> std::vector<not_null<PeerListRow*>>;
	void updateState();

	const not_null<Window::SessionController*> _controller;
	std::vector<PeerSummary> _summaries;
	std::map<ID, PeerSummary> _summaryByDialog;
	base::flat_map<not_null<PeerData*>, std::vector<PeerListRowId>> _rowsByPeer;
	base::flat_set<PeerListRowId> _selectedIds;
	QStringList _searchWords;
	rpl::variable<int> _selectedCount = 0;
	rpl::variable<int> _visibleCount = 0;
	rpl::variable<bool> _allVisibleSelected = false;
	rpl::variable<bool> _empty = false;

};

ArchivePeersController::ArchivePeersController(
	not_null<Window::SessionController*> controller,
	std::vector<PeerSummary> summaries)
: _controller(controller)
, _summaries(std::move(summaries)) {
	for (const auto &summary : _summaries) {
		_summaryByDialog.emplace(summary.dialogId, summary);
	}
	_empty = _summaries.empty();
}

Main::Session &ArchivePeersController::session() const {
	return _controller->session();
}

void ArchivePeersController::prepare() {
	delegate()->peerListSetTitle(tr::ayu_ArchiveClearByChat());
	delegate()->peerListSetSearchMode(PeerListSearchMode::Enabled);

	if (_summaries.empty()) {
		delegate()->peerListSetDescription(
			object_ptr<Ui::FlatLabel>(
				nullptr,
				tr::ayu_ArchiveNoData(),
				st::boxLabel));
		delegate()->peerListRefreshRows();
		updateState();
		return;
	}

	delegate()->peerListSetAboveWidget(
		object_ptr<Ui::PaddingWrap<Ui::FlatLabel>>(
			nullptr,
			object_ptr<Ui::FlatLabel>(
				nullptr,
				tr::ayu_ArchiveManageHint(),
				st::boxDividerLabel),
			st::boxRowPadding));

	for (const auto &summary : _summaries) {
		auto row = std::make_unique<ArchivePeerRow>(&session(), summary);
		if (const auto peer = row->resolvedPeer()) {
			_rowsByPeer[peer].push_back(row->id());
		}
		delegate()->peerListAppendRow(std::move(row));
	}
	session().changes().peerUpdates(
		Data::PeerUpdate::Flag::Photo
	) | rpl::on_next([=](const Data::PeerUpdate &update) {
		const auto it = _rowsByPeer.find(update.peer);
		if (it == _rowsByPeer.end()) {
			return;
		}
		for (const auto rowId : it->second) {
			if (const auto row = delegate()->peerListFindRow(rowId)) {
				static_cast<ArchivePeerRow*>(row)->refreshUserpic();
				row->invalidatePixmapsCache();
				delegate()->peerListUpdateRow(row);
			}
		}
	}, lifetime());
	delegate()->peerListRefreshRows();
	updateState();
}

void ArchivePeersController::rowClicked(not_null<PeerListRow*> row) {
	const auto check = !row->checked();
	delegate()->peerListSetRowChecked(row, check);
	if (check) {
		_selectedIds.emplace(row->id());
	} else {
		_selectedIds.remove(row->id());
	}
	updateState();
}

void ArchivePeersController::rowRightActionClicked(
		not_null<PeerListRow*> row) {
	const auto dialogId = static_cast<ID>(row->id());
	const auto it = _summaryByDialog.find(dialogId);
	if (it == _summaryByDialog.end()) {
		return;
	}
	OpenArchivedChatHistory(_controller, it->second);
}

base::unique_qptr<Ui::PopupMenu> ArchivePeersController::rowContextMenu(
		QWidget *parent,
		not_null<PeerListRow*> row) {
	const auto dialogId = static_cast<ID>(row->id());
	const auto it = _summaryByDialog.find(dialogId);
	if (it == _summaryByDialog.end()) {
		return nullptr;
	}
	const auto summary = it->second;
	const auto rowId = row->id();
	const auto controller = _controller;
	const auto weak = base::make_weak(this);
	auto menu = base::make_unique_q<Ui::PopupMenu>(
		parent,
		st::popupMenuWithIcons);
	menu->addAction(
		tr::ayu_ArchiveViewLogs(tr::now),
		[=] {
			OpenArchivedChatHistory(controller, summary);
		},
		&st::menuIconShowInChat);
	if (const auto peer = ResolvePeerForDialog(
			&controller->session(),
			summary.dialogId,
			summary.peerType,
			true)) {
		menu->addAction(
			tr::ayu_ArchiveOpenChat(tr::now),
			[=] {
				controller->hideLayer();
				controller->showPeerHistory(peer);
			},
			&st::menuIconChats);
	}
	menu->addAction(
		tr::ayu_ArchiveDeleteLogs(tr::now),
		[=] {
			if (weak) {
				weak->deleteSelected({ rowId });
			}
		},
		&st::menuIconDelete);
	return menu;
}

bool ArchivePeersController::trackSelectedList() {
	return false;
}

bool ArchivePeersController::empty() const {
	return _empty.current();
}

bool ArchivePeersController::allSelected() const {
	return _allVisibleSelected.current();
}

std::vector<PeerListRowId> ArchivePeersController::selectedIds() const {
	return std::vector<PeerListRowId>(
		_selectedIds.begin(),
		_selectedIds.end());
}

rpl::producer<int> ArchivePeersController::selectedCountValue() const {
	return _selectedCount.value();
}

rpl::producer<int> ArchivePeersController::visibleCountValue() const {
	return _visibleCount.value();
}

rpl::producer<bool> ArchivePeersController::allSelectedValue() const {
	return _allVisibleSelected.value();
}

rpl::producer<bool> ArchivePeersController::emptyValue() const {
	return _empty.value();
}

void ArchivePeersController::setSearchQuery(const QString &query) {
	auto words = TextUtilities::PrepareSearchWords(query);
	if (_searchWords != words) {
		_searchWords = std::move(words);
		updateState();
	}
}

bool ArchivePeersController::rowMatchesSearch(
		not_null<PeerListRow*> row) const {
	if (_searchWords.isEmpty()) {
		return true;
	}
	const auto &words = row->generateNameWords();
	for (const auto &searchWord : _searchWords) {
		const auto matched = ranges::any_of(
			words,
			[&](const QString &nameWord) {
				return nameWord.startsWith(searchWord);
			});
		if (!matched) {
			return false;
		}
	}
	return true;
}

auto ArchivePeersController::visibleRows() const
-> std::vector<not_null<PeerListRow*>> {
	const auto total = delegate()->peerListFullRowsCount();
	auto result = std::vector<not_null<PeerListRow*>>();
	result.reserve(total);
	for (auto i = 0; i < total; ++i) {
		const auto row = delegate()->peerListRowAt(i);
		if (rowMatchesSearch(row)) {
			result.push_back(row);
		}
	}
	return result;
}

void ArchivePeersController::updateState() {
	const auto rows = visibleRows();
	const auto visibleCount = int(rows.size());
	const auto allVisible = (visibleCount > 0)
		&& ranges::all_of(rows, [&](not_null<PeerListRow*> row) {
			return _selectedIds.contains(row->id());
		});
	_visibleCount = visibleCount;
	_allVisibleSelected = allVisible;
	_selectedCount = int(_selectedIds.size());
	_empty = (delegate()->peerListFullRowsCount() == 0);
}

void ArchivePeersController::toggleSelectAll() {
	const auto rows = visibleRows();
	if (rows.empty()) {
		return;
	}
	const auto select = !allSelected();
	for (const auto &row : rows) {
		if (row->checked() != select) {
			delegate()->peerListSetRowChecked(row, select);
		}
		if (select) {
			_selectedIds.emplace(row->id());
		} else {
			_selectedIds.remove(row->id());
		}
	}
	updateState();
}

void ArchivePeersController::deleteSelected(
		const std::vector<PeerListRowId> &selectedIds) {
	if (selectedIds.empty()) {
		return;
	}
	struct TargetDialog {
		PeerListRowId rowId = 0;
		ID dialogId = 0;
		int peerType = 0;
	};
	auto targets = std::vector<TargetDialog>();
	targets.reserve(selectedIds.size());
	auto totalBytes = int64(0);
	for (const auto id : selectedIds) {
		const auto dialogId = static_cast<ID>(id);
		const auto it = _summaryByDialog.find(dialogId);
		const auto peerType = (it != _summaryByDialog.end())
			? it->second.peerType
			: 0;
		if (it != _summaryByDialog.end()) {
			totalBytes += it->second.totalBytes;
		}
		targets.push_back({ id, dialogId, peerType });
	}
	const auto userId = SessionUserId(&session());
	const auto count = int(selectedIds.size());
	const auto sizeText = Ui::FormatSizeText(totalBytes);
	const auto controller = _controller;
	const auto weak = base::make_weak(this);
	controller->show(Ui::MakeConfirmBox({
		.text = tr::ayu_ArchiveDeleteSelectedText(
			tr::now,
			lt_count,
			count,
			lt_item,
			sizeText),
		.confirmed = [=](Fn<void()> &&close) {
			for (const auto &target : targets) {
				clearDialogArchive(userId, target.dialogId);
				if (const auto peer = ResolvePeerForDialog(
						&controller->session(),
						target.dialogId,
						target.peerType)) {
					if (const auto history = peer->owner().historyLoaded(peer)) {
						history->destroyDeletedMessages(0);
					}
				}
				if (weak) {
					weak->_selectedIds.remove(target.rowId);
					weak->_summaryByDialog.erase(target.dialogId);
					if (const auto row = weak->delegate()->peerListFindRow(target.rowId)) {
						weak->delegate()->peerListRemoveRow(row);
					}
				}
			}
			close();
			if (weak) {
				weak->delegate()->peerListRefreshRows();
				weak->updateState();
			}
			controller->showToast(tr::ayu_ArchiveSelectedClearedToast(
				tr::now,
				lt_count,
				count));
		},
		.confirmText = tr::ayu_ArchiveDeleteAllConfirm(),
		.cancelText = tr::lng_cancel(),
		.confirmStyle = &st::attentionBoxButton,
	}));
}

} // namespace

void ShowClearAllArchiveBox(not_null<Window::SessionController*> controller) {
	const auto stats = getStats();
	if (stats.messageCount == 0 && stats.totalBytes == 0) {
		controller->showToast(tr::ayu_ArchiveAlreadyEmpty(tr::now));
		return;
	}
	const auto text = tr::ayu_ArchiveDeleteAllText(
		tr::now,
		lt_count1,
		QString::number(stats.peerCount),
		lt_count2,
		QString::number(stats.messageCount),
		lt_item,
		Ui::FormatSizeText(stats.totalBytes));
	controller->show(Ui::MakeConfirmBox({
		.text = text,
		.confirmed = [=](Fn<void()> &&close) {
			clearAll();
			DestroyDeletedMessagesInAllAccounts();
			close();
			controller->showToast(tr::ayu_ArchiveClearedToast(tr::now));
		},
		.confirmText = tr::ayu_ArchiveDeleteAllConfirm(),
		.cancelText = tr::lng_cancel(),
		.confirmStyle = &st::attentionBoxButton,
	}));
}

void ShowClearArchiveByPeerBox(
		not_null<Window::SessionController*> controller) {
	const auto userId = SessionUserId(&controller->session());
	auto summaries = getPeerSummaries(userId);
	auto listController = std::make_unique<ArchivePeersController>(
		controller,
		std::move(summaries));
	const auto rawController = listController.get();

	const auto initBox = [=](not_null<PeerListBox*> box) {
		if (!rawController->empty()) {
			box->appendQueryChangedCallback([=](const QString &query) {
				rawController->setSearchQuery(query);
			});
			const auto selectAllText = rawController->allSelectedValue(
			) | rpl::map([](bool all) {
				return all
					? tr::ayu_ArchiveDeselectAll(tr::now)
					: tr::ayu_ArchiveSelectAll(tr::now);
			});
			const auto selectAllButton = box->addLeftButton(
				selectAllText,
				[=] {
					rawController->toggleSelectAll();
				});
			rawController->visibleCountValue(
			) | rpl::on_next([=](int count) {
				selectAllButton->setAttribute(
					Qt::WA_TransparentForMouseEvents,
					count <= 0);
				selectAllButton->setDisabled(count <= 0);
			}, selectAllButton->lifetime());

			const auto deleteText = rawController->selectedCountValue(
			) | rpl::map([](int count) {
				return (count > 0)
					? tr::ayu_ArchiveDeleteSelected(
						tr::now,
						lt_count,
						count)
					: tr::ayu_ArchiveDeleteAllConfirm(tr::now);
			});
			const auto deleteButton = box->addButton(
				deleteText,
				[=] {
					const auto selectedIds = rawController->selectedIds();
					if (selectedIds.empty()) {
						return;
					}
					rawController->deleteSelected(selectedIds);
				},
				st::attentionBoxButton);
			rawController->selectedCountValue(
			) | rpl::on_next([=](int count) {
				deleteButton->setAttribute(
					Qt::WA_TransparentForMouseEvents,
					count <= 0);
				deleteButton->setDisabled(count <= 0);
			}, deleteButton->lifetime());

			const auto weakBox = base::make_weak(box.get());
			rawController->emptyValue(
			) | rpl::filter([](bool empty) {
				return empty;
			}) | rpl::on_next([=] {
				if (weakBox) {
					weakBox->closeBox();
				}
			}, box->lifetime());
		}
		box->addButton(tr::lng_cancel(), [=] {
			box->closeBox();
		});
	};

	controller->show(Box<PeerListBox>(std::move(listController), initBox));
}

rpl::producer<QString> ArchiveSummaryLabel(not_null<Main::Session*> session) {
	const auto userId = SessionUserId(session);
	return rpl::single(rpl::empty) | rpl::then(
		changes()
	) | rpl::map([=] {
		const auto stats = getStats(userId);
		if (stats.messageCount == 0 && stats.totalBytes == 0) {
			return tr::ayu_ArchiveEmptyLabel(tr::now);
		}
		return tr::ayu_ArchiveChatsSummary(
			tr::now,
			lt_count,
			stats.peerCount,
			lt_item,
			Ui::FormatSizeText(stats.totalBytes));
	});
}

} // namespace AyuArchive
