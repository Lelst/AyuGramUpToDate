// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#pragma once

namespace Ui {
class VerticalLayout;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace AyuDrawerOrder {

void Apply(not_null<Ui::VerticalLayout*> menu);
void ShowDrawerOrderBox(not_null<Window::SessionController*> controller);

} // namespace AyuDrawerOrder
