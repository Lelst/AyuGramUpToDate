// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#include "ayu/ui/ayu_drawer_order.h"

#include "api/api_news_feed.h"
#include "ayu/ayu_settings.h"
#include "base/algorithm.h"
#include "lang_auto.h"
#include "main/main_app_config.h"
#include "main/main_session.h"
#include "settings/settings_common.h"
#include "ui/layers/generic_box.h"
#include "ui/painter.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/shadow.h"
#include "ui/wrap/slide_wrap.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/wrap/vertical_layout_reorder.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_icons.h"
#include "styles/style_boxes.h"
#include "styles/style_info.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "styles/style_wallet.h"

#include <QtGui/QPainter>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AyuDrawerOrder {
namespace {

struct DrawerItemEntry {
	const char *id = nullptr;
	Fn<rpl::producer<QString>()> title;
	Fn<QString()> titleNow;
	const style::icon *icon = nullptr;
	Fn<bool(not_null<Window::SessionController*>, const AyuSettings&)> visible;
};

class DragHandle final : public Ui::RpWidget {
public:
	explicit DragHandle(not_null<Ui::RpWidget*> parent)
	: Ui::RpWidget(parent) {
		setAttribute(Qt::WA_TransparentForMouseEvents);
		const auto &icon = st::usernamesReorderIcon;
		resize(icon.width(), icon.height());
	}

protected:
	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		st::usernamesReorderIcon.paintInCenter(p, rect());
	}

};

[[nodiscard]] const std::vector<DrawerItemEntry> &Items() {
	static const auto kItems = std::vector<DrawerItemEntry>{
		{
			.id = "newGroup",
			.title = [] { return tr::lng_create_group_title(); },
			.titleNow = [] { return tr::lng_create_group_title(tr::now); },
			.icon = &st::menuIconGroups,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showNewGroupInDrawer();
			},
		},
		{
			.id = "newChannel",
			.title = [] { return tr::lng_create_channel_title(); },
			.titleNow = [] { return tr::lng_create_channel_title(tr::now); },
			.icon = &st::menuIconChannel,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showNewChannelInDrawer();
			},
		},
		{
			.id = "contacts",
			.title = [] { return tr::lng_menu_contacts(); },
			.titleNow = [] { return tr::lng_menu_contacts(tr::now); },
			.icon = &st::menuIconUserShow,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showContactsInDrawer();
			},
		},
		{
			.id = "calls",
			.title = [] { return tr::lng_menu_calls(); },
			.titleNow = [] { return tr::lng_menu_calls(tr::now); },
			.icon = &st::menuIconPhone,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showCallsInDrawer();
			},
		},
		{
			.id = "savedMessages",
			.title = [] { return tr::lng_saved_messages(); },
			.titleNow = [] { return tr::lng_saved_messages(tr::now); },
			.icon = &st::menuIconSavedMessages,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showSavedMessagesInDrawer();
			},
		},
		{
			.id = "lRead",
			.title = [] { return tr::ayu_LReadMessages(); },
			.titleNow = [] { return tr::ayu_LReadMessages(tr::now); },
			.icon = &st::ayuLReadMenuIcon,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showLReadToggleInDrawer();
			},
		},
		{
			.id = "sRead",
			.title = [] { return tr::ayu_SReadMessages(); },
			.titleNow = [] { return tr::ayu_SReadMessages(tr::now); },
			.icon = &st::ayuSReadMenuIcon,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showSReadToggleInDrawer();
			},
		},
		{
			.id = "money",
			.title = [] { return tr::lng_wallet_menu(); },
			.titleNow = [] { return tr::lng_wallet_menu(tr::now); },
			.icon = &st::walletMenuIcon,
			.visible = [](
					not_null<Window::SessionController*> controller,
					const AyuSettings &s) {
				return s.showMoneyInDrawer()
					&& controller->session().appConfig().walletAvailable();
			},
		},
		{
			.id = "news",
			.title = [] { return tr::lng_menu_news(); },
			.titleNow = [] { return tr::lng_menu_news(tr::now); },
			.icon = &st::menuIconNews,
			.visible = [](
					not_null<Window::SessionController*> controller,
					const AyuSettings &s) {
				return s.showNewsInDrawer()
					&& Api::NewsAvailable(&controller->session());
			},
		},
		{
			.id = "settings",
			.title = [] { return tr::lng_menu_settings(); },
			.titleNow = [] { return tr::lng_menu_settings(tr::now); },
			.icon = &st::menuIconSettings,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &) {
				return true;
			},
		},
		{
			.id = "nightMode",
			.title = [] { return tr::lng_menu_night_mode(); },
			.titleNow = [] { return tr::lng_menu_night_mode(tr::now); },
			.icon = &st::menuIconNightMode,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showNightModeToggleInDrawer();
			},
		},
		{
			.id = "ghostMode",
			.title = [] { return tr::ayu_GhostModeToggle(); },
			.titleNow = [] { return tr::ayu_GhostModeToggle(tr::now); },
			.icon = &st::ayuGhostIcon,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showGhostToggleInDrawer();
			},
		},
#if defined Q_OS_WIN || defined Q_OS_MAC
		{
			.id = "streamerMode",
			.title = [] { return tr::ayu_StreamerModeToggle(); },
			.titleNow = [] { return tr::ayu_StreamerModeToggle(tr::now); },
			.icon = &st::ayuStreamerModeMenuIcon,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showStreamerToggleInDrawer();
			},
		},
#endif // Q_OS_WIN || Q_OS_MAC
		{
			.id = "localBookmarks",
			.title = [] { return tr::ayu_LocalBookmarksDrawer(); },
			.titleNow = [] { return tr::ayu_LocalBookmarksDrawer(tr::now); },
			.icon = &st::menuIconFave,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.enableLocalBookmarks()
					&& s.showLocalBookmarksInDrawer();
			},
		},
		{
			.id = "clearArchive",
			.title = [] { return tr::ayu_ClearArchiveDrawer(); },
			.titleNow = [] { return tr::ayu_ClearArchiveDrawer(tr::now); },
			.icon = &st::menuIconDelete,
			.visible = [](
					not_null<Window::SessionController*>,
					const AyuSettings &s) {
				return s.showClearArchiveInDrawer();
			},
		},
	};
	return kItems;
}

[[nodiscard]] const DrawerItemEntry *FindItem(const std::string &id) {
	for (const auto &item : Items()) {
		if (id == item.id) {
			return &item;
		}
	}
	return nullptr;
}

[[nodiscard]] std::vector<std::string> DefaultOrder() {
	auto result = std::vector<std::string>();
	const auto &items = Items();
	result.reserve(items.size());
	for (const auto &item : items) {
		result.emplace_back(item.id);
	}
	return result;
}

[[nodiscard]] std::vector<std::string> NormalizedOrder(
		const std::vector<std::string> &saved) {
	auto result = std::vector<std::string>();
	auto seen = std::unordered_set<std::string>();
	result.reserve(Items().size());
	for (const auto &id : saved) {
		if (FindItem(id) && seen.emplace(id).second) {
			result.push_back(id);
		}
	}
	for (const auto &item : Items()) {
		auto id = std::string(item.id);
		if (seen.emplace(id).second) {
			result.push_back(std::move(id));
		}
	}
	return result;
}

[[nodiscard]] Ui::SettingsButton *ExtractButton(
		not_null<Ui::RpWidget*> widget) {
	if (const auto button = dynamic_cast<Ui::SettingsButton*>(widget.get())) {
		return button;
	}
	if (const auto wrap = dynamic_cast<Ui::SlideWrap<Ui::SettingsButton>*>(
			widget.get())) {
		return wrap->entity();
	}
	return nullptr;
}

} // namespace

void Apply(not_null<Ui::VerticalLayout*> menu) {
	const auto saved = AyuSettings::getInstance().drawerButtonsOrder();
	if (saved.empty()) {
		return;
	}

	const auto count = menu->count();
	auto startIndex = 0;
	for (auto i = 0; i != count; ++i) {
		if (dynamic_cast<Ui::PlainShadow*>(menu->widgetAt(i).get())) {
			startIndex = i + 1;
			break;
		}
	}
	if (count - startIndex < 2) {
		return;
	}

	auto labelToId = std::unordered_map<QString, std::string>();
	auto defaultRank = std::unordered_map<std::string, int>();
	const auto &items = Items();
	for (auto i = 0; i != int(items.size()); ++i) {
		labelToId.emplace(items[i].titleNow(), items[i].id);
		defaultRank.emplace(items[i].id, i);
	}

	auto savedRank = std::unordered_map<std::string, int>();
	for (auto i = 0; i != int(saved.size()); ++i) {
		savedRank.emplace(saved[i], i);
	}

	struct RowEntry {
		not_null<Ui::RpWidget*> widget;
		int rank = 0;
		int originalIndex = 0;
	};
	auto rows = std::vector<RowEntry>();
	rows.reserve(count - startIndex);
	for (auto i = startIndex; i != count; ++i) {
		const auto widget = menu->widgetAt(i);
		auto rank = 10000 + i;
		if (const auto button = ExtractButton(widget)) {
			const auto label = button->accessibilityName();
			if (const auto it = labelToId.find(label); it != labelToId.end()) {
				if (const auto s = savedRank.find(it->second);
					s != savedRank.end()) {
					rank = s->second;
				} else if (const auto d = defaultRank.find(it->second);
					d != defaultRank.end()) {
					rank = int(saved.size()) + d->second;
				}
			}
		}
		rows.push_back({ widget, rank, i });
	}

	std::stable_sort(rows.begin(), rows.end(), [](
			const RowEntry &a,
			const RowEntry &b) {
		return (a.rank != b.rank)
			? (a.rank < b.rank)
			: (a.originalIndex < b.originalIndex);
	});

	for (auto target = 0; target != int(rows.size()); ++target) {
		const auto desiredWidget = rows[target].widget;
		const auto desiredIndex = startIndex + target;
		if (menu->widgetAt(desiredIndex) == desiredWidget) {
			continue;
		}
		for (auto cur = desiredIndex + 1; cur != count; ++cur) {
			if (menu->widgetAt(cur) == desiredWidget) {
				menu->reorderRows(cur, desiredIndex);
				break;
			}
		}
	}
}

void ShowDrawerOrderBox(not_null<Window::SessionController*> controller) {
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(tr::ayu_DrawerOrderTitle());

		struct State {
			std::vector<std::string> fullOrder;
			std::vector<std::string> visibleIds;
			std::vector<int> visibleSlots;
			std::unique_ptr<Ui::VerticalLayoutReorder> reorder;
		};
		const auto state = box->lifetime().make_state<State>();
		const auto &settings = AyuSettings::getInstance();
		state->fullOrder = NormalizedOrder(settings.drawerButtonsOrder());

		const auto computeVisible = [&](const std::vector<std::string> &order) {
			state->visibleIds.clear();
			state->visibleSlots.clear();
			for (auto i = 0; i != int(order.size()); ++i) {
				if (const auto item = FindItem(order[i])) {
					if (item->visible(controller, settings)) {
						state->visibleIds.push_back(order[i]);
						state->visibleSlots.push_back(i);
					}
				}
			}
		};
		computeVisible(state->fullOrder);

		box->addRow(
			object_ptr<Ui::FlatLabel>(
				box,
				(state->visibleIds.size() >= 2)
					? tr::ayu_DrawerOrderHint()
					: tr::ayu_DrawerOrderEmpty(),
				st::boxDividerLabel),
			st::boxRowPadding);
		box->addSkip(st::boxLittleSkip);

		const auto list = box->addRow(
			object_ptr<Ui::VerticalLayout>(box),
			QMargins());

		const auto rebuildList = [=] {
			state->reorder = nullptr;
			list->clear();
			for (const auto &id : state->visibleIds) {
				const auto item = FindItem(id);
				if (!item) {
					continue;
				}
				auto button = Settings::CreateButtonWithIcon(
					list,
					item->title(),
					st::settingsButton,
					{ item->icon });
				const auto raw = button.data();
				raw->setCursor(style::cur_sizeall);
				const auto handle = Ui::CreateChild<DragHandle>(raw);
				handle->show();
				raw->sizeValue(
				) | rpl::on_next([=](QSize size) {
					handle->moveToRight(
						st::settingsButton.padding.right(),
						(size.height() - handle->height()) / 2,
						size.width());
				}, handle->lifetime());
				list->add(std::move(button));
			}
			if (state->visibleIds.size() >= 2) {
				state->reorder = std::make_unique<Ui::VerticalLayoutReorder>(
					list);
				state->reorder->updates(
				) | rpl::on_next([=](Ui::VerticalLayoutReorder::Single data) {
					using ReorderState = Ui::VerticalLayoutReorder::State;
					if (data.state == ReorderState::Applied) {
						base::reorder(
							state->visibleIds,
							data.oldPosition,
							data.newPosition);
					}
				}, list->lifetime());
				state->reorder->start();
			}
		};
		rebuildList();

		if (state->visibleIds.size() >= 2) {
			box->addLeftButton(tr::ayu_DrawerOrderReset(), [=] {
				state->fullOrder = DefaultOrder();
				computeVisible(state->fullOrder);
				rebuildList();
				list->resizeToWidth(box->width());
			});
			box->addButton(tr::lng_settings_save(), [=] {
				auto merged = state->fullOrder;
				for (auto i = 0; i != int(state->visibleIds.size()); ++i) {
					merged[state->visibleSlots[i]] = state->visibleIds[i];
				}
				if (merged == DefaultOrder()) {
					AyuSettings::getInstance().setDrawerButtonsOrder({});
				} else {
					AyuSettings::getInstance().setDrawerButtonsOrder(
						std::move(merged));
				}
				box->closeBox();
			});
			box->addButton(tr::lng_cancel(), [=] {
				box->closeBox();
			});
		} else {
			box->addButton(tr::lng_close(), [=] {
				box->closeBox();
			});
		}
	}));
}

} // namespace AyuDrawerOrder
