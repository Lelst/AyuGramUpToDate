// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/ui/message_history/history_section.h"

#include "apiwrap.h"
#include "ayu/ayu_settings.h"
#include "ayu/features/message_shot/message_shot.h"
#include "ayu/ui/message_history/history_inner.h"
#include "base/timer.h"
#include "core/shortcuts.h"
#include "data/data_channel.h"
#include "data/data_session.h"
#include "history/view/history_view_top_bar_widget.h"
#include "info/profile/info_profile_values.h"
#include "lang/lang_keys.h"
#include "lang_auto.h"
#include "profile/profile_back_button.h"
#include "ui/boxes/confirm_box.h"
#include "ui/chat/chat_style.h"
#include "ui/controls/swipe_handler.h"
#include "ui/controls/userpic_button.h"
#include "ui/effects/animations.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/scroll_area.h"
#include "ui/widgets/shadow.h"
#include "ui/ui_utility.h"
#include "window/themes/window_theme.h"
#include "window/window_adaptive.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_styles.h"
#include "styles/style_chat.h"
#include "styles/style_chat_helpers.h"
#include "styles/style_info.h"

namespace MessageHistory {

class FixedBar final : public Ui::RpWidget {
public:
	FixedBar(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		not_null<PeerData*> peer,
		bool searchEnabled,
		QString fallbackTitle = QString());

	[[nodiscard]] rpl::producer<> searchCancelRequests() const;
	[[nodiscard]] rpl::producer<QString> searchRequests() const;
	[[nodiscard]] rpl::producer<ChatMode> chatModeChanges() const;

	void setChatMode(ChatMode mode, bool notify = true);

	// When animating mode is enabled the content is hidden and the
	// whole fixed bar acts like a back button.
	void setAnimatingMode(bool enabled);

	void goBack();
	void showSearch();
	void restoreSearchQuery(const QString &query);
	bool setSearchFocus();

protected:
	void mousePressEvent(QMouseEvent *e) override;
	void paintEvent(QPaintEvent *e) override;
	int resizeGetHeight(int newWidth) override;

private:
	void toggleSearch();
	void cancelSearch();
	void searchUpdated();
	void applySearch();
	void searchAnimationCallback();
	void updateTogglesVisibility();
	[[nodiscard]] bool searchOverlayActive() const;

	not_null<Window::SessionController*> _controller;
	not_null<PeerData*> _peer;
	QString _fallbackTitle;
	rpl::variable<ChatMode> _chatMode = ChatMode::Deleted;
	rpl::event_stream<ChatMode> _chatModeChanges;
	object_ptr<Ui::InputField> _field;
	object_ptr<Profile::BackButton> _backButton;
	object_ptr<Ui::IconButton> _search;
	object_ptr<Ui::CrossButton> _cancel;
	object_ptr<Ui::RoundButton> _modeToggle;
	object_ptr<Ui::RoundButton> _diffToggle;

	Ui::Animations::Simple _searchShownAnimation;
	bool _searchShown = false;
	bool _searchEnabled = true;
	bool _animatingMode = false;
	base::Timer _searchTimer;

	rpl::event_stream<> _searchCancelRequests;
	rpl::event_stream<QString> _searchRequests;

};

object_ptr<Window::SectionWidget> SectionMemento::createWidget(
	QWidget *parent,
	not_null<Window::SessionController*> controller,
	Window::Column column,
	const QRect &geometry) {
	if (column == Window::Column::Third) {
		return nullptr;
	}
	auto result = object_ptr<Widget>(
		parent,
		controller,
		_peer,
		_itemId,
		_topicId,
		_fallbackTitle);
	result->setInternalState(geometry, this);
	return result;
}

FixedBar::FixedBar(
	QWidget *parent,
	not_null<Window::SessionController*> controller,
	not_null<PeerData*> peer,
	bool searchEnabled,
	QString fallbackTitle)
: RpWidget(parent)
, _controller(controller)
, _peer(peer)
, _fallbackTitle(std::move(fallbackTitle))
, _field(this, st::defaultMultiSelectSearchField, tr::lng_dlg_filter())
, _backButton(this)
, _search(this, st::topBarSearch)
, _cancel(this, st::historyAdminLogCancelSearch)
, _modeToggle(searchEnabled
	? object_ptr<Ui::RoundButton>(
		this,
		tr::ayu_HistoryModeDeleted(),
		st::ayuHistoryTopBarPill)
	: object_ptr<Ui::RoundButton>{ nullptr })
, _diffToggle(
	this,
	AyuSettings::getInstance().showEditHistoryDiffValue(
	) | rpl::map([](bool enabled) {
		return enabled
			? tr::ayu_HistoryDiffMode(tr::now)
			: tr::ayu_HistoryDefaultMode(tr::now);
	}),
	st::ayuHistoryTopBarPill)
, _searchEnabled(searchEnabled) {
	_backButton->moveToLeft(0, 0);
	_backButton->setClickedCallback([=] { goBack(); });
	_search->setClickedCallback([=] { showSearch(); });
	_cancel->setClickedCallback([=] { cancelSearch(); });
	if (_modeToggle) {
		_modeToggle->setFullRadius(true);
		_modeToggle->setTextTransform(
			Ui::RoundButtonTextTransform::NoTransform);
		_modeToggle->setText(_chatMode.value() | rpl::map([](ChatMode mode) {
			return (mode == ChatMode::Edits)
				? tr::ayu_HistoryModeEdits(tr::now)
				: tr::ayu_HistoryModeDeleted(tr::now);
		}));
		_modeToggle->setClickedCallback([=] {
			setChatMode((_chatMode.current() == ChatMode::Deleted)
				? ChatMode::Edits
				: ChatMode::Deleted);
		});
		_modeToggle->widthValue(
		) | rpl::on_next([=](int) {
			if (width() > 0) {
				resizeToWidth(width());
			}
		}, lifetime());
	}
	_diffToggle->setFullRadius(true);
	_diffToggle->setTextTransform(Ui::RoundButtonTextTransform::NoTransform);
	_diffToggle->setClickedCallback([=] {
		auto &settings = AyuSettings::getInstance();
		settings.setShowEditHistoryDiff(!settings.showEditHistoryDiff());
		if (width() > 0) {
			resizeToWidth(width());
		}
	});
	_diffToggle->widthValue(
	) | rpl::on_next([=](int) {
		if (width() > 0) {
			resizeToWidth(width());
		}
	}, lifetime());
	AyuSettings::getInstance().showEditHistoryDiffChanges(
	) | rpl::on_next([=] {
		if (width() > 0) {
			resizeToWidth(width());
		}
	}, lifetime());
	updateTogglesVisibility();
	_field->hide();
	_field->cancelled() | rpl::on_next([=] {
		cancelSearch();
	}, _field->lifetime());
	_field->changes() | rpl::on_next([=] {
		searchUpdated();
	}, _field->lifetime());
	_field->submits(
	) | rpl::on_next([=] { applySearch(); }, _field->lifetime());
	_searchTimer.setCallback([=] { applySearch(); });

	_cancel->hide(anim::type::instant);
	if (!_searchEnabled) {
		_search->hide();
	}

	Info::Profile::NameValue(peer) | rpl::on_next([=](QString name) {
		_backButton->setText(!name.isEmpty() ? name : _fallbackTitle);
	}, _backButton->lifetime());
	const auto userpic = Ui::CreateChild<Ui::UserpicButton>(
		_backButton.get(),
		peer,
		st::topBarInfoButton);
	if (peer->isMinimalLoaded()) {
		userpic->setPointerCursor(true);
		userpic->setClickedCallback([controller, peer] {
			controller->showPeerHistory(peer);
		});
	} else {
		userpic->setAttribute(Qt::WA_TransparentForMouseEvents);
	}
	_backButton->setWidget(userpic);
}

void FixedBar::goBack() {
	_controller->showBackFromStack();
}

bool FixedBar::setSearchFocus() {
	if (_searchShown) {
		_field->setFocus();
		return true;
	}
	return false;
}

void FixedBar::showSearch() {
	if (_searchEnabled && !_searchShown) {
		toggleSearch();
	}
}

void FixedBar::restoreSearchQuery(const QString &query) {
	if (!_searchEnabled) {
		return;
	}
	_searchShownAnimation.stop();
	_searchTimer.cancel();
	_searchShown = !query.isEmpty();
	_field->setText(query);
	_searchTimer.cancel();
	_cancel->toggle(_searchShown, anim::type::instant);
	_search->setDisabled(_searchShown);
	_search->setIconOverride(
		_searchShown ? &st::topBarSearch.icon : nullptr,
		_searchShown ? &st::topBarSearch.icon : nullptr);
	_search->setRippleColorOverride(
		_searchShown ? &st::topBarBg : nullptr);
	_search->setCursor(
		_searchShown ? style::cur_default : style::cur_pointer);
	_backButton->setOpacity(_searchShown ? 0. : 1.);
	if (!_animatingMode) {
		_field->setVisible(_searchShown);
	}
	updateTogglesVisibility();
	if (width() > 0) {
		resizeToWidth(width());
	}
}

void FixedBar::toggleSearch() {
	_searchShown = !_searchShown;
	_cancel->toggle(_searchShown, anim::type::normal);
	_searchShownAnimation.start(
		[=] { searchAnimationCallback(); },
		_searchShown ? 0. : 1.,
		_searchShown ? 1. : 0.,
		st::historyAdminLogSearchSlideDuration);
	_search->setDisabled(_searchShown);
	if (_searchShown) {
		_field->show();
		_field->setFocus();
	} else {
		_searchCancelRequests.fire({});
	}
	updateTogglesVisibility();
}

void FixedBar::searchAnimationCallback() {
	if (!_searchShownAnimation.animating()) {
		_field->setVisible(_searchShown);
		_search->setIconOverride(
			_searchShown ? &st::topBarSearch.icon : nullptr,
			_searchShown ? &st::topBarSearch.icon : nullptr);
		_search->setRippleColorOverride(
			_searchShown ? &st::topBarBg : nullptr);
		_search->setCursor(
			_searchShown ? style::cur_default : style::cur_pointer);
		_backButton->setOpacity(1.);
		updateTogglesVisibility();
	}
	resizeToWidth(width());
}

void FixedBar::cancelSearch() {
	if (_searchShown) {
		if (!_field->getLastText().isEmpty()) {
			_field->clear();
			_field->setFocus();
			applySearch();
		} else {
			toggleSearch();
		}
	}
}

void FixedBar::searchUpdated() {
	if (_field->getLastText().isEmpty()) {
		applySearch();
	} else {
		_searchTimer.callOnce(AutoSearchTimeout);
	}
}

void FixedBar::applySearch() {
	_searchRequests.fire_copy(_field->getLastText());
}

rpl::producer<> FixedBar::searchCancelRequests() const {
	return _searchCancelRequests.events();
}

rpl::producer<QString> FixedBar::searchRequests() const {
	return _searchRequests.events();
}

rpl::producer<ChatMode> FixedBar::chatModeChanges() const {
	return _chatModeChanges.events();
}

void FixedBar::setChatMode(ChatMode mode, bool notify) {
	if (_chatMode.current() == mode) {
		return;
	}
	_chatMode = mode;
	updateTogglesVisibility();
	if (width() > 0) {
		resizeToWidth(width());
	}
	if (notify) {
		_chatModeChanges.fire_copy(mode);
	}
}

bool FixedBar::searchOverlayActive() const {
	return _searchShown || _searchShownAnimation.animating();
}

void FixedBar::updateTogglesVisibility() {
	if (_animatingMode || searchOverlayActive()) {
		if (_modeToggle) {
			_modeToggle->hide();
		}
		_diffToggle->hide();
		return;
	}
	if (_modeToggle) {
		_modeToggle->setVisible(_searchEnabled);
	}
	_diffToggle->setVisible(
		!_searchEnabled || (_chatMode.current() == ChatMode::Edits));
}

int FixedBar::resizeGetHeight(int newWidth) {
	const auto offset = st::historySendRight + st::lineWidth;
	const auto gap = st::ayuHistoryTopBarPillSkip;
	const auto searchShownLeft = st::topBarArrowPadding.left();
	const auto searchHiddenLeft = _searchEnabled
		? newWidth - _search->width() - offset
		: newWidth;
	const auto searchShown = _searchShownAnimation.value(
		_searchShown ? 1. : 0.);
	const auto searchCurrentLeft = anim::interpolate(
		searchHiddenLeft,
		searchShownLeft,
		searchShown);
	if (_searchEnabled) {
		_search->moveToLeft(searchCurrentLeft, 0, newWidth);
	}
	const auto newHeight = _backButton->height();
	const auto searchActive = searchOverlayActive();
	auto rightEdge = searchHiddenLeft;
	if (!searchActive && !_animatingMode) {
		if (_searchEnabled) {
			if (_modeToggle) {
				rightEdge -= gap + _modeToggle->width();
				_modeToggle->moveToLeft(
					rightEdge,
					(newHeight - _modeToggle->height()) / 2,
					newWidth);
			}
			if (_chatMode.current() == ChatMode::Edits) {
				rightEdge -= gap + _diffToggle->width();
				_diffToggle->moveToLeft(
					rightEdge,
					(newHeight - _diffToggle->height()) / 2,
					newWidth);
			}
		} else {
			rightEdge = newWidth
				- st::ayuHistoryTopBarPillRight
				- _diffToggle->width();
			_diffToggle->moveToLeft(
				rightEdge,
				(newHeight - _diffToggle->height()) / 2,
				newWidth);
		}
	}
	const auto backWidth = (!searchActive && !_animatingMode)
		? std::min(searchCurrentLeft, rightEdge)
		: searchCurrentLeft;
	_backButton->setOpacity(1. - searchShown);
	_backButton->resizeToWidth(std::max(backWidth, 0));
	_backButton->moveToLeft(0, 0, newWidth);

	const auto cancelLeft = newWidth - _cancel->width() - offset;
	_cancel->moveToLeft(cancelLeft, 0, newWidth);

	const auto fieldLeft = searchShownLeft + _search->width();
	_field->setGeometryToLeft(
		fieldLeft,
		st::historyAdminLogSearchTop,
		std::max(cancelLeft - fieldLeft, 0),
		_field->height(),
		newWidth);

	return newHeight;
}

void FixedBar::setAnimatingMode(bool enabled) {
	if (_animatingMode != enabled) {
		_animatingMode = enabled;
		setCursor(_animatingMode ? style::cur_pointer : style::cur_default);
		if (_animatingMode) {
			setAttribute(Qt::WA_OpaquePaintEvent, false);
			hideChildren();
		} else {
			setAttribute(Qt::WA_OpaquePaintEvent);
			showChildren();
			_field->setVisible(_searchShown);
			_cancel->toggle(_searchShown, anim::type::instant);
			if (!_searchEnabled) {
				_search->hide();
			}
			updateTogglesVisibility();
			if (width() > 0) {
				resizeToWidth(width());
			}
		}
		show();
	}
}

void FixedBar::paintEvent(QPaintEvent *e) {
	if (!_animatingMode) {
		auto p = QPainter(this);
		p.fillRect(e->rect(), st::topBarBg);
	}
}

void FixedBar::mousePressEvent(QMouseEvent *e) {
	if (e->button() == Qt::LeftButton) {
		goBack();
	} else {
		Ui::RpWidget::mousePressEvent(e);
	}
}

Widget::Widget(
	QWidget *parent,
	not_null<Window::SessionController*> controller,
	not_null<PeerData*> peer,
	FullMsgId itemId,
	ID topicId,
	QString fallbackTitle)
: Window::SectionWidget(parent, controller, rpl::single<PeerData*>(peer))
, _scroll(this, st::historyScroll, false)
, _fixedBar(this, controller, peer, !itemId, fallbackTitle)
, _fixedBarShadow(this)
, _selectionBar(this, controller)
, _itemId(itemId)
, _topicId(topicId)
, _fallbackTitle(std::move(fallbackTitle)) {
	_fixedBar->move(0, 0);
	_fixedBar->resizeToWidth(width());
	_fixedBar->searchCancelRequests(
	) | rpl::on_next([=] {
		setInnerFocus();
	}, lifetime());
	_fixedBar->searchRequests(
	) | rpl::on_next([=](const QString &query) {
		_inner->applySearch(query);
	}, lifetime());
	_fixedBar->chatModeChanges(
	) | rpl::on_next([=](ChatMode mode) {
		_inner->setChatMode(mode);
	}, lifetime());
	_fixedBar->show();

	_selectionBar->setActiveChat(
		HistoryView::TopBarWidget::ActiveChat{
			.key = peer->owner().history(peer),
			.section = HistoryView::TopBarWidget::Section::Pinned,
		},
		nullptr);
	_selectionBar->setCustomTitle(
		!peer->name().isEmpty() ? peer->name() : _fallbackTitle);
	_selectionBar->move(0, 0);
	_selectionBar->hide();
	_selectionBar->forwardSelectionRequest(
	) | rpl::on_next([=] {
		_inner->forwardSelected();
	}, _selectionBar->lifetime());
	_selectionBar->deleteSelectionRequest(
	) | rpl::on_next([=] {
		_inner->confirmDeleteSelected();
	}, _selectionBar->lifetime());
	_selectionBar->messageShotSelectionRequest(
	) | rpl::on_next([=] {
		AyuFeatures::MessageShot::Wrapper(
			_inner.data(),
			controller,
			crl::guard(_inner.data(), [=] { _inner->clearSelected(); }));
	}, _selectionBar->lifetime());
	_selectionBar->clearSelectionRequest(
	) | rpl::on_next([=] {
		_inner->clearSelected();
	}, _selectionBar->lifetime());

	_fixedBarShadow->raise();

	controller->adaptive().value(
	) | rpl::on_next([=] {
		updateAdaptiveLayout();
	}, lifetime());

	_inner = _scroll->setOwnedWidget(object_ptr<InnerWidget>(
		this,
		controller,
		peer,
		itemId,
		topicId));
	_inner->scrollToSignal(
	) | rpl::on_next([=](int top) {
		_scroll->scrollToY(top);
	}, lifetime());

	_inner->selectedCountChanges(
	) | rpl::on_next([=](int count) {
		_selectionBar->showSelected({
			.count = count,
			.canDeleteCount = count,
			.canForwardCount = count,
		});
		_selectionBar->setVisible(count > 0);
		if (count > 0) {
			_selectionBar->raise();
		}
	}, lifetime());

	_scroll->move(0, _fixedBar->height());
	_scroll->show();
	_scroll->scrolls(
	) | rpl::on_next([=] {
		onScroll();
	}, lifetime());

	setupShortcuts();
	setupSwipeBack();
}

void Widget::updateAdaptiveLayout() {
	_fixedBarShadow->moveToLeft(
		controller()->adaptive().isOneColumn()
			? 0
			: st::lineWidth,
		_fixedBar->height());
}

not_null<PeerData*> Widget::channel() const {
	return _inner->peer();
}

Dialogs::RowDescriptor Widget::activeChat() const {
	return {
		channel()->owner().history(channel()),
		FullMsgId(channel()->id, ShowAtUnreadMsgId)
	};
}

QPixmap Widget::grabForShowAnimation(
		const Window::SectionSlideParams &params) {
	if (params.withTopBarShadow) _fixedBarShadow->hide();
	auto result = Ui::GrabWidget(this);
	if (params.withTopBarShadow) _fixedBarShadow->show();
	return result;
}

void Widget::doSetInnerFocus() {
	if (!_fixedBar->setSearchFocus()) {
		_inner->setFocus();
	}
}

bool Widget::showInternal(
	not_null<Window::SectionMemento*> memento,
	const Window::SectionShow &params) {
	if (const auto logMemento = dynamic_cast<SectionMemento*>(memento.get())) {
		if (logMemento->getPeer() == channel()
			&& logMemento->getItemId() == _itemId
			&& logMemento->getTopicId() == _topicId) {
			restoreState(logMemento);
			return true;
		}
	}
	return false;
}

void Widget::setInternalState(
		const QRect &geometry,
		not_null<SectionMemento*> memento) {
	setGeometry(geometry);
	Ui::SendPendingMoveResizeEvents(this);
	restoreState(memento);
}

void Widget::setupShortcuts() {
	Shortcuts::Requests(
	) | rpl::filter([=] {
		return Ui::AppInFocus()
			&& Ui::InFocusChain(this)
			&& !controller()->isLayerShown()
			&& isActiveWindow();
	}) | rpl::on_next([=](not_null<Shortcuts::Request*> request) {
		using Command = Shortcuts::Command;
		request->check(Command::Search, 2) && request->handle([=] {
			_fixedBar->showSearch();
			return true;
		});
	}, lifetime());
}

void Widget::setupSwipeBack() {
	auto update = [=](Ui::Controls::SwipeContextData data) {
		if (data.translation > 0) {
			if (!_swipeBackData.callback) {
				_swipeBackData = Ui::Controls::SetupSwipeBack(
					this,
					[=]() -> std::pair<QColor, QColor> {
						const auto context = controller()->preparePaintContext({
							.theme = _inner->theme(),
						});
						return {
							context.st->msgServiceBg()->c,
							context.st->msgServiceFg()->c,
						};
					});
			}
			_swipeBackData.callback(data);
			return;
		} else if (_swipeBackData.lifetime) {
			_swipeBackData = {};
		}
	};

	auto init = [=](Ui::Controls::SwipeHandlerInitData data) {
		if (data.direction == Qt::RightToLeft) {
			return Ui::Controls::DefaultSwipeBackHandlerFinishData([=] {
				controller()->showBackFromStack();
			});
		}
		return Ui::Controls::SwipeHandlerFinishData();
	};

	Ui::Controls::SetupSwipeHandler({
		.widget = _inner.data(),
		.scroll = _scroll.data(),
		.update = std::move(update),
		.init = std::move(init),
	});
}

std::shared_ptr<Window::SectionMemento> Widget::createMemento() {
	auto result = std::make_shared<SectionMemento>(
		channel(),
		_itemId,
		_topicId,
		_fallbackTitle);
	saveState(result.get());
	return result;
}

void Widget::saveState(not_null<SectionMemento*> memento) {
	memento->setScrollTop(_scroll->scrollTop());
	_inner->saveState(memento);
}

void Widget::restoreState(not_null<SectionMemento*> memento) {
	if (!_itemId) {
		_fixedBar->setChatMode(memento->chatMode(), false);
	}
	_inner->restoreState(memento);
	if (!_itemId) {
		_fixedBar->restoreSearchQuery(_inner->searchQuery());
	}
	const auto scrollTop = memento->getScrollTop();
	_scroll->scrollToY(scrollTop);
	_inner->setVisibleTopBottom(scrollTop, scrollTop + _scroll->height());
}

void Widget::resizeEvent(QResizeEvent *e) {
	if (!width() || !height()) {
		return;
	}

	auto contentWidth = width();

	const auto delta = takeTopDelta();
	auto newScrollTop = _scroll->scrollTop() + delta;
	_fixedBar->resizeToWidth(contentWidth);
	_fixedBarShadow->resize(contentWidth, st::lineWidth);
	_selectionBar->resizeToWidth(contentWidth);

	auto bottom = height();
	auto scrollHeight = bottom - _fixedBar->height();
	auto scrollSize = QSize(contentWidth, scrollHeight);
	if (_scroll->size() != scrollSize) {
		_scroll->resize(scrollSize);
		_inner->resizeToWidth(scrollSize.width(), _scroll->height());
		_inner->restoreScrollPosition();
	}

	if (!_scroll->isHidden()) {
		if (delta) {
			_scroll->scrollToY(newScrollTop);
		}
		auto scrollTop = _scroll->scrollTop();
		_inner->setVisibleTopBottom(scrollTop, scrollTop + _scroll->height());
	}
}

void Widget::paintEvent(QPaintEvent *e) {
	if (animatingShow()) {
		SectionWidget::paintEvent(e);
		return;
	} else if (controller()->contentOverlapped(this, e)) {
		return;
	}
	//if (hasPendingResizedItems()) {
	//	updateListSize();
	//}

	//auto ms = crl::now();
	//_historyDownShown.step(ms);

	const auto clip = e->rect();
	SectionWidget::PaintBackground(controller(), _inner->theme(), this, clip);
}

void Widget::onScroll() {
	const auto scrollTop = _scroll->scrollTop();
	_inner->setVisibleTopBottom(scrollTop, scrollTop + _scroll->height());
}

void Widget::showAnimatedHook(
	const Window::SectionSlideParams &params) {
	_fixedBar->setAnimatingMode(true);
	if (params.withTopBarShadow) _fixedBarShadow->show();
}

void Widget::showFinishedHook() {
	_fixedBar->setAnimatingMode(false);
	_selectionBar->setVisible(!_inner->getSelectedIds().empty());
}

bool Widget::floatPlayerHandleWheelEvent(QEvent *e) {
	return _scroll->viewportEvent(e);
}

QRect Widget::floatPlayerAvailableRect() {
	return mapToGlobal(_scroll->geometry());
}

} // namespace MessageHistory
