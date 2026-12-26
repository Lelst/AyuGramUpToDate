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
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "ui/painter.h"
#include "ui/ui_utility.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/scroll_area.h"
#include "ui/wrap/slide_wrap.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/wrap/vertical_layout_reorder.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_icons.h"
#include "styles/style_info.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "styles/style_wallet.h"
#include "styles/style_widgets.h"

#include <rpl/combine.h>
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
	QString searchId;
	Fn<rpl::producer<QString>()> title;
	Fn<QString()> titleNow;
	const style::icon *icon = nullptr;
	Fn<bool(not_null<Main::Session*>)> available;
	bool hasToggle = true;
	Fn<bool(const AyuSettings&)> getter;
	Fn<void(AyuSettings&, bool)> setter;
	Fn<rpl::producer<bool>(const AyuSettings&)> value;
};

class DragHandle final : public Ui::RpWidget {
public:
	explicit DragHandle(not_null<Ui::RpWidget*> parent);

protected:
	void paintEvent(QPaintEvent *e) override;

};

DragHandle::DragHandle(not_null<Ui::RpWidget*> parent)
: Ui::RpWidget(parent) {
	setAttribute(Qt::WA_TransparentForMouseEvents);
	const auto &icon = st::usernamesReorderIcon;
	resize(icon.width(), icon.height());
}

void DragHandle::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	st::usernamesReorderIcon.paintInCenter(p, rect());
}

[[nodiscard]] const std::vector<DrawerItemEntry> &Items() {
	static const auto kItems = std::vector<DrawerItemEntry>{
		{
			.id = "newGroup",
			.searchId = u"ayu/showNewGroupInDrawer"_q,
			.title = [] { return tr::lng_create_group_title(); },
			.titleNow = [] { return tr::lng_create_group_title(tr::now); },
			.icon = &st::menuIconGroups,
			.getter = [](const AyuSettings &s) {
				return s.showNewGroupInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowNewGroupInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showNewGroupInDrawerValue();
			},
		},
		{
			.id = "newChannel",
			.searchId = u"ayu/showNewChannelInDrawer"_q,
			.title = [] { return tr::lng_create_channel_title(); },
			.titleNow = [] { return tr::lng_create_channel_title(tr::now); },
			.icon = &st::menuIconChannel,
			.getter = [](const AyuSettings &s) {
				return s.showNewChannelInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowNewChannelInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showNewChannelInDrawerValue();
			},
		},
		{
			.id = "contacts",
			.searchId = u"ayu/showContactsInDrawer"_q,
			.title = [] { return tr::lng_menu_contacts(); },
			.titleNow = [] { return tr::lng_menu_contacts(tr::now); },
			.icon = &st::menuIconUserShow,
			.getter = [](const AyuSettings &s) {
				return s.showContactsInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowContactsInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showContactsInDrawerValue();
			},
		},
		{
			.id = "calls",
			.searchId = u"ayu/showCallsInDrawer"_q,
			.title = [] { return tr::lng_menu_calls(); },
			.titleNow = [] { return tr::lng_menu_calls(tr::now); },
			.icon = &st::menuIconPhone,
			.getter = [](const AyuSettings &s) {
				return s.showCallsInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowCallsInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showCallsInDrawerValue();
			},
		},
		{
			.id = "savedMessages",
			.searchId = u"ayu/showSavedMessagesInDrawer"_q,
			.title = [] { return tr::lng_saved_messages(); },
			.titleNow = [] { return tr::lng_saved_messages(tr::now); },
			.icon = &st::menuIconSavedMessages,
			.getter = [](const AyuSettings &s) {
				return s.showSavedMessagesInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowSavedMessagesInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showSavedMessagesInDrawerValue();
			},
		},
		{
			.id = "lRead",
			.searchId = u"ayu/showLReadToggleInDrawer"_q,
			.title = [] { return tr::ayu_LReadMessages(); },
			.titleNow = [] { return tr::ayu_LReadMessages(tr::now); },
			.icon = &st::ayuLReadMenuIcon,
			.getter = [](const AyuSettings &s) {
				return s.showLReadToggleInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowLReadToggleInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showLReadToggleInDrawerValue();
			},
		},
		{
			.id = "sRead",
			.searchId = u"ayu/showSReadToggleInDrawer"_q,
			.title = [] { return tr::ayu_SReadMessages(); },
			.titleNow = [] { return tr::ayu_SReadMessages(tr::now); },
			.icon = &st::ayuSReadMenuIcon,
			.getter = [](const AyuSettings &s) {
				return s.showSReadToggleInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowSReadToggleInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showSReadToggleInDrawerValue();
			},
		},
		{
			.id = "money",
			.searchId = u"ayu/showMoneyInDrawer"_q,
			.title = [] { return tr::lng_wallet_menu(); },
			.titleNow = [] { return tr::lng_wallet_menu(tr::now); },
			.icon = &st::walletMenuIcon,
			.available = [](not_null<Main::Session*> session) {
				return session->appConfig().walletAvailable();
			},
			.getter = [](const AyuSettings &s) {
				return s.showMoneyInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowMoneyInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showMoneyInDrawerValue();
			},
		},
		{
			.id = "news",
			.searchId = u"ayu/showNewsInDrawer"_q,
			.title = [] { return tr::lng_menu_news(); },
			.titleNow = [] { return tr::lng_menu_news(tr::now); },
			.icon = &st::menuIconNews,
			.available = [](not_null<Main::Session*> session) {
				return Api::NewsAvailable(session);
			},
			.getter = [](const AyuSettings &s) {
				return s.showNewsInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowNewsInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showNewsInDrawerValue();
			},
		},
		{
			.id = "settings",
			.title = [] { return tr::lng_menu_settings(); },
			.titleNow = [] { return tr::lng_menu_settings(tr::now); },
			.icon = &st::menuIconSettings,
			.hasToggle = false,
		},
		{
			.id = "nightMode",
			.searchId = u"ayu/showNightModeToggleInDrawer"_q,
			.title = [] { return tr::lng_menu_night_mode(); },
			.titleNow = [] { return tr::lng_menu_night_mode(tr::now); },
			.icon = &st::menuIconNightMode,
			.getter = [](const AyuSettings &s) {
				return s.showNightModeToggleInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowNightModeToggleInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showNightModeToggleInDrawerValue();
			},
		},
		{
			.id = "ghostMode",
			.searchId = u"ayu/showGhostToggleInDrawer"_q,
			.title = [] { return tr::ayu_GhostModeToggle(); },
			.titleNow = [] { return tr::ayu_GhostModeToggle(tr::now); },
			.icon = &st::ayuGhostIcon,
			.getter = [](const AyuSettings &s) {
				return s.showGhostToggleInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowGhostToggleInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showGhostToggleInDrawerValue();
			},
		},
#if defined Q_OS_WIN || defined Q_OS_MAC
		{
			.id = "streamerMode",
			.searchId = u"ayu/showStreamerToggleInDrawer"_q,
			.title = [] { return tr::ayu_StreamerModeToggle(); },
			.titleNow = [] { return tr::ayu_StreamerModeToggle(tr::now); },
			.icon = &st::ayuStreamerModeMenuIcon,
			.getter = [](const AyuSettings &s) {
				return s.showStreamerToggleInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowStreamerToggleInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showStreamerToggleInDrawerValue();
			},
		},
#endif // Q_OS_WIN || Q_OS_MAC
		{
			.id = "localBookmarks",
			.searchId = u"ayu/showLocalBookmarksInDrawer"_q,
			.title = [] { return tr::ayu_LocalBookmarksDrawer(); },
			.titleNow = [] { return tr::ayu_LocalBookmarksDrawer(tr::now); },
			.icon = &st::menuIconFave,
			.available = [](not_null<Main::Session*>) {
				return AyuSettings::getInstance().enableLocalBookmarks();
			},
			.getter = [](const AyuSettings &s) {
				return s.showLocalBookmarksInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowLocalBookmarksInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showLocalBookmarksInDrawerValue();
			},
		},
		{
			.id = "clearArchive",
			.searchId = u"ayu/showClearArchiveInDrawer"_q,
			.title = [] { return tr::ayu_ClearArchiveDrawer(); },
			.titleNow = [] { return tr::ayu_ClearArchiveDrawer(tr::now); },
			.icon = &st::menuIconDelete,
			.getter = [](const AyuSettings &s) {
				return s.showClearArchiveInDrawer();
			},
			.setter = [](AyuSettings &s, bool v) {
				s.setShowClearArchiveInDrawer(v);
			},
			.value = [](const AyuSettings &s) {
				return s.showClearArchiveInDrawerValue();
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

[[nodiscard]] int ComputeToggleWidth(bool materialSwitches) {
	const auto &toggle = st::settingsButton.toggle;
	const auto diameter = materialSwitches
		? toggle.diameter
		: st::defaultToggleDiameter;
	return 2 * toggle.border + diameter + toggle.width;
}

[[nodiscard]] Ui::ScrollArea *FindEnclosingScrollArea(QWidget *widget) {
	for (auto current = widget ? widget->parentWidget() : nullptr;
			current != nullptr;
			current = current->parentWidget()) {
		if (const auto scroll = dynamic_cast<Ui::ScrollArea*>(current)) {
			return scroll;
		}
	}
	return nullptr;
}

} // namespace

void Apply(not_null<Ui::VerticalLayout*> menu, int startIndex) {
	const auto saved = AyuSettings::getInstance().drawerButtonsOrder();
	if (saved.empty()) {
		return;
	}

	const auto count = menu->count();
	if (startIndex < 0 || count - startIndex < 2) {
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

void BuildDraggableDrawerList(Settings::Builder::SectionBuilder &builder) {
	builder.add([](const Settings::Builder::BuildContext &ctx) {
		v::match(ctx, [&](const Settings::Builder::WidgetContext &wctx) {
			const auto container = wctx.container;
			const auto controller = wctx.controller;
			const auto session = &controller->session();
			const auto previewId = wctx.previewControlId();
			if (!previewId.isEmpty()) {
				for (const auto &item : Items()) {
					if (!item.hasToggle || item.searchId != previewId) {
						continue;
					}
					if (item.available && !item.available(session)) {
						return;
					}
					const auto button = container->add(
						Settings::CreateButtonWithIcon(
							container,
							item.title(),
							st::settingsButton,
							{ item.icon }));
					const auto &settings = AyuSettings::getInstance();
					button->toggleOn(item.value(settings));
					button->toggledValue(
					) | rpl::filter([getter = item.getter](bool enabled) {
						return (enabled != getter(AyuSettings::getInstance()));
					}) | rpl::on_next([setter = item.setter](bool enabled) {
						setter(AyuSettings::getInstance(), enabled);
					}, button->lifetime());
					if (wctx.highlights) {
						wctx.highlights->push_back({
							item.searchId,
							{ button, {} },
						});
					}
					return;
				}
				return;
			}

			struct State {
				std::vector<std::string> fullOrder;
				std::vector<std::string> displayedIds;
				std::vector<int> displayedSlots;
				std::unordered_map<std::string, not_null<Ui::RpWidget*>>
					rowWidgets;
				std::unique_ptr<Ui::VerticalLayoutReorder> reorder;
				rpl::lifetime reorderLifetime;
				bool dragging = false;
			};

			const auto list = container->add(
				object_ptr<Ui::VerticalLayout>(container));
			const auto state = list->lifetime().make_state<State>();
			state->fullOrder = NormalizedOrder(
				AyuSettings::getInstance().drawerButtonsOrder());

			const auto computeDisplayed = [=](
					const std::vector<std::string> &order) {
				state->displayedIds.clear();
				state->displayedSlots.clear();
				for (auto i = 0; i != int(order.size()); ++i) {
					const auto item = FindItem(order[i]);
					if (!item) {
						continue;
					}
					if (item->available && !item->available(session)) {
						continue;
					}
					state->displayedIds.push_back(order[i]);
					state->displayedSlots.push_back(i);
				}
			};
			computeDisplayed(state->fullOrder);

			const auto startReorder = [=] {
				state->reorderLifetime.destroy();
				state->reorder = nullptr;
				if (state->displayedIds.size() < 2) {
					return;
				}
				Ui::PostponeCall(list, [=] {
					state->reorderLifetime.destroy();
					state->reorder = nullptr;
					if (state->displayedIds.size() < 2
						|| list->count() < 2) {
						return;
					}
					if (const auto scroll = FindEnclosingScrollArea(list)) {
						state->reorder =
							std::make_unique<Ui::VerticalLayoutReorder>(
								list,
								scroll);
					} else {
						state->reorder =
							std::make_unique<Ui::VerticalLayoutReorder>(
								list);
					}
					state->reorder->updates(
					) | rpl::on_next([=](
							Ui::VerticalLayoutReorder::Single data) {
						using ReorderState
							= Ui::VerticalLayoutReorder::State;
						if (data.state == ReorderState::Started) {
							state->dragging = true;
							return;
						}
						if (data.state == ReorderState::Applied) {
							base::reorder(
								state->displayedIds,
								data.oldPosition,
								data.newPosition);
							auto merged = state->fullOrder;
							for (auto i = 0;
									i != int(state->displayedIds.size());
									++i) {
								merged[state->displayedSlots[i]]
									= state->displayedIds[i];
							}
							state->fullOrder = merged;
							if (merged == DefaultOrder()) {
								AyuSettings::getInstance()
									.setDrawerButtonsOrder({});
							} else {
								AyuSettings::getInstance()
									.setDrawerButtonsOrder(
										std::move(merged));
							}
						}
						Ui::PostponeCall(list, [=] {
							state->dragging = false;
						});
					}, state->reorderLifetime);
					state->reorder->start();
				});
			};

			const auto &settings = AyuSettings::getInstance();
			const auto gap = st::boxLittleSkip;
			const auto basePadding = st::settingsButton.padding;
			for (const auto &id : state->displayedIds) {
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
				const auto handle = Ui::CreateChild<DragHandle>(raw);
				handle->show();
				rpl::combine(
					raw->sizeValue(),
					settings.materialSwitchesValue()
				) | rpl::on_next([=](QSize size, bool materialSwitches) {
					const auto dynamicOffset = st::settingsButton.toggleSkip
						+ ComputeToggleWidth(materialSwitches)
						+ gap;
					handle->moveToRight(
						dynamicOffset,
						(size.height() - handle->height()) / 2,
						size.width());
				}, handle->lifetime());

				if (item->hasToggle) {
					raw->setPaddingOverride(style::margins(
						basePadding.left(),
						basePadding.top(),
						handle->width() + 2 * gap,
						basePadding.bottom()));
					raw->toggleOn(item->value(settings), true);
					raw->setClickedCallback([
						state,
						getter = item->getter,
						setter = item->setter
					] {
						if (state->dragging) {
							return;
						}
						auto &s = AyuSettings::getInstance();
						setter(s, !getter(s));
					});
				} else {
					raw->setCursor(style::cur_sizeall);
					settings.materialSwitchesValue(
					) | rpl::on_next([=](bool materialSwitches) {
						const auto toggleColumn = st::settingsButton.toggleSkip
							+ ComputeToggleWidth(materialSwitches);
						raw->setPaddingOverride(style::margins(
							basePadding.left(),
							basePadding.top(),
							toggleColumn + handle->width() + 2 * gap,
							basePadding.bottom()));
						raw->update();
					}, raw->lifetime());
				}

				if (wctx.highlights && !item->searchId.isEmpty()) {
					wctx.highlights->push_back({
						item->searchId,
						{ raw, {} },
					});
				}
				state->rowWidgets.emplace(id, raw);
				list->add(std::move(button));
			}
			startReorder();

			const auto resetWrap = container->add(
				object_ptr<Ui::SlideWrap<Ui::SettingsButton>>(
					container,
					object_ptr<Ui::SettingsButton>(
						container,
						tr::ayu_DrawerOrderReset(),
						st::settingsButtonLightNoIcon)));
			resetWrap->entity()->setClickedCallback([=] {
				state->reorderLifetime.destroy();
				state->reorder = nullptr;
				state->dragging = false;
				AyuSettings::getInstance().setDrawerButtonsOrder({});
				state->fullOrder = DefaultOrder();
				computeDisplayed(state->fullOrder);
				const auto count = list->count();
				auto target = 0;
				for (const auto &id : state->displayedIds) {
					if (target >= count) {
						break;
					}
					const auto it = state->rowWidgets.find(id);
					if (it == state->rowWidgets.end()) {
						continue;
					}
					const auto desiredWidget = it->second;
					if (list->widgetAt(target) != desiredWidget) {
						for (auto cur = target + 1; cur != count; ++cur) {
							if (list->widgetAt(cur) == desiredWidget) {
								list->reorderRows(cur, target);
								break;
							}
						}
					}
					++target;
				}
				list->resizeToWidth(container->width());
				startReorder();
			});
			resetWrap->toggleOn(
				AyuSettings::getInstance().drawerButtonsOrderValue(
				) | rpl::map([](const std::vector<std::string> &order) {
					return !order.empty();
				}));
			resetWrap->finishAnimating();
		}, [&](const Settings::Builder::SearchContext &sctx) {
			const auto &settings = AyuSettings::getInstance();
			for (const auto &item : Items()) {
				if (!item.hasToggle || item.searchId.isEmpty()) {
					continue;
				}
				if (item.available && !item.available(sctx.session)) {
					continue;
				}
				sctx.entries->push_back({
					.id = item.searchId,
					.title = item.titleNow(),
					.section = sctx.sectionId,
					.icon = { item.icon },
					.checkIcon = item.getter(settings)
						? Settings::Builder::SearchEntryCheckIcon::Checked
						: Settings::Builder::SearchEntryCheckIcon::Unchecked,
				});
			}
		});
	});
}

} // namespace AyuDrawerOrder
