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

#include <emuframework/PromoDialogs.hh>
#include <emuframework/BackupFolder.hh>
#include <emuframework/EmuApp.hh>
#include <emuframework/viewUtils.hh>
import imagine;
import std;

namespace EmuEx
{

namespace
{

// The compiled-in ApplicationMeta name/id are the free package's
// (e.g. BitNES / app.bitnes.android); the Pro package is the same
// binary under a different package name, detected by
// isProAppPackage(). Display name and store id follow the package
// actually running.
std::string appDisplayName()
{
	return isProAppPackage() ?
		std::format("{} Pro", ApplicationMeta::name) :
		std::string{ApplicationMeta::name};
}

// Pro package id derived from the free id by inserting "pro" before
// ".android" (app.bitnes.android -> app.bitnespro.android). Only the
// BitEmulator systems with a free+Pro pair follow this rule; the
// unreleased systems still carry upstream ids, so anything else
// returns empty and callers fall back to a plain message instead of
// a broken store link.
std::string proAppId()
{
	std::string_view id{ApplicationMeta::id};
	static constexpr std::string_view freeIds[] =
	{
		"app.bitnes.android",
		"app.bitgbc.android",
		"app.bitgba.android",
		"app.bitn64.android",
		"app.bitpce.android",
		"app.bitps.android",
		"app.bitsaturn.android",
	};
	for(auto freeId : freeIds)
	{
		if(id == freeId)
			return std::format("{}pro.android",
				id.substr(0, id.size() - std::string_view{".android"}.size()));
	}
	return {};
}

std::string ownAppId()
{
	if(isProAppPackage())
	{
		if(auto proId = proAppId(); proId.size())
			return proId;
	}
	return ApplicationMeta::id;
}

void openStorePage(EmuApp &app, std::string_view id)
{
	app.appContext().openURL(
		std::format("https://play.google.com/store/apps/details?id={}", id));
}

class PromoAlertView : public BaseAlertView
{
public:
	struct Item
	{
		const char *label;
		TextMenuItem::SelectDelegate onSelect;
	};

	PromoAlertView(ViewAttachParams attach, std::string label,
		std::initializer_list<Item> items):
		BaseAlertView{attach, label, item}
	{
		for(auto &i : items)
			item.emplace_back(i.label, attach, i.onSelect);
	}

private:
	std::vector<TextMenuItem> item;
};

} // namespace

void showProFeatureDialog(EmuApp &app, ViewAttachParams attach,
	std::string_view feature)
{
	auto proId = proAppId();
	if(proId.empty())
	{
		app.postMessage(4, false,
			std::format("{} is available in the Pro version", feature));
		return;
	}
	// suppress the review prompt for the rest of this app session:
	// don't ask for a review right after telling the user a feature
	// needs the Pro version
	app.proDialogShownThisSession = true;
	auto label = std::format("Pro feature\n\n{} is available in {} Pro.",
		feature, ApplicationMeta::name);
	auto proIdPtr = std::make_shared<const std::string>(proId);
	pushAndShowModalView(std::make_unique<PromoAlertView>(attach, label,
		std::initializer_list<PromoAlertView::Item>
		{
			{"Get Pro", [proIdPtr]
			{
				gAppContext().openURL(std::format(
					"https://play.google.com/store/apps/details?id={}",
					*proIdPtr));
			}},
			{"Not now", []{}},
		}));
}

void onContentClosedForReviewPrompt(EmuApp &app)
{
	// reviewPromptState: 0 = never shown, 1..2 = shown that many
	// times and answered "Later", 3 = done (rated, dismissed for
	// good, or shown the maximum 3 times)
	if(app.reviewPromptState >= 3)
		return;
	app.reviewSessionCount++;
	bool due = app.reviewPromptState == 0 ?
		app.reviewSessionCount >= 5 :
		app.reviewSessionCount >= app.reviewLastShownSession + 10;
	if(!due || app.proDialogShownThisSession)
	{
		app.saveConfigNow();
		return;
	}
	app.reviewPromptState++;
	app.reviewLastShownSession = app.reviewSessionCount;
	if(app.reviewPromptState >= 3)
		app.reviewPromptState = 3;
	app.saveConfigNow();
	auto name = appDisplayName();
	auto label = std::format(
		"Enjoying {}?\n\nThanks for using {}! If you're enjoying it, "
		"a review on Google Play helps a lot.", name, name);
	pushAndShowModalView(std::make_unique<PromoAlertView>(
		app.attachParams(), label,
		std::initializer_list<PromoAlertView::Item>
		{
			{"Rate on Google Play", [&app]
			{
				app.reviewPromptState = 3;
				app.saveConfigNow();
				openStorePage(app, ownAppId());
			}},
			{"Later", []{}},
			{"Don't show again", [&app]
			{
				app.reviewPromptState = 3;
				app.saveConfigNow();
			}},
		}));
}

}
