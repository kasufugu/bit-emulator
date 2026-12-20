#pragma once

/*  This file is part of EmuFramework.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with EmuFramework.  If not, see <http://www.gnu.org/licenses/> */

#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gui/View.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <string_view>
#endif

namespace EmuEx
{

using namespace IG;

class EmuApp;

// Pro purchase / review prompt dialogs. Both are plain in-app alerts
// that link out to the Play Store page; no proprietary review SDK is
// used (it would conflict with the GPL), and the wording offers no
// incentive and does not ask for a specific star rating.

// Shown when a Pro-only item is selected in the free package.
// feature is a short noun phrase, e.g. "Grid customization".
void showProFeatureDialog(EmuApp &app, ViewAttachParams attach,
	std::string_view feature);

// Called after Close Content returns to the main menu. Counts the
// closed-game session and shows the review prompt when due
// (5th close, then every +10 after "Later", at most 3 times).
void onContentClosedForReviewPrompt(EmuApp &app);

}
