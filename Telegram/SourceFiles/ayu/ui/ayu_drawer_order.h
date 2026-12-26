// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#pragma once

namespace Settings::Builder {
class SectionBuilder;
} // namespace Settings::Builder

namespace Ui {
class VerticalLayout;
} // namespace Ui

namespace AyuDrawerOrder {

void Apply(not_null<Ui::VerticalLayout*> menu, int startIndex);
void BuildDraggableDrawerList(Settings::Builder::SectionBuilder &builder);

} // namespace AyuDrawerOrder
