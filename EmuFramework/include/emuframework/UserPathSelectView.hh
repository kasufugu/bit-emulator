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

#include <emuframework/EmuApp.hh>
#include <emuframework/EmuAppHelper.hh>
#include <emuframework/FilePicker.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gui/TableView.hh>
#include <imagine/gui/MenuItem.hh>
#include <imagine/util/container/ArrayList.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <format>
#endif

namespace EmuEx
{

inline FS::FileString localPathDisplayName(std::string_view);

class UserPathSelectView : public TableView, public EmuAppHelper
{
public:
	UserPathSelectView(UTF16Convertible auto &&name, ViewAttachParams attach, FS::PathString initialDir,
		std::invocable<CStringView> auto &&onPathChange):
		TableView{IG_forward(name), attach, item},
		selectFolder
		{
			"Select Folder", attach,
			[=](View &view, const Input::Event &e)
			{
				auto &thisView = asThis(view);
				// Only the system folder picker opens, with no view
				// pushed underneath it; selection and cancel both
				// land back on this screen.
				FilePicker::selectDirectory(view.attachParams(), e,
					thisView.useCustomDir ? std::string_view{thisView.customDir} : std::string_view{},
					[=, &thisView](CStringView path, std::string_view displayName)
					{
						onPathChange(path);
						thisView.useCustomDir = true;
						thisView.customDir = path;
						thisView.currentFolder.compile(std::format(
							"Current Folder: {}",
							displayName.size() ? std::string{displayName} :
							std::string{localPathDisplayName(path)}));
					});
			}
		},
		sameAsContent
		{
			"Same As Content", attach,
			[=](View &view)
			{
				onPathChange(optionUserPathContentToken);
				view.dismiss();
			}
		},
		sameAsSaves
		{
			"Same As Saves", attach,
			[=](View &view)
			{
				onPathChange("");
				view.dismiss();
			}
		},
		currentFolder
		{
			initialDir.empty() ? std::string{"Current Folder: Not Set"} :
				std::format("Current Folder: {}",
					[&]() -> std::string
					{
						if(auto name = EmuApp::get(attach.appContext()).folderDisplayName(initialDir);
							name.size())
							return std::string{name};
						return std::string{localPathDisplayName(initialDir)};
					}()),
			attach, []() {}
		},
		searchDir{initialDir}
	{
		item.emplace_back(&selectFolder);
		item.emplace_back(&sameAsContent);
		item.emplace_back(&sameAsSaves);
		item.emplace_back(&currentFolder);
	};

	void appendItem(TextMenuItem &i) { item.emplace_back(&i); }

	// Pass the raw configured path (empty/token when unset) so Select
	// Folder can tell a custom folder from a resolved default folder.
	void setCustomDir(std::string_view path)
	{
		useCustomDir = true;
		customDir = path == optionUserPathContentToken ? "" : path;
	}

protected:
	TextMenuItem selectFolder;
	TextMenuItem sameAsContent;
	TextMenuItem sameAsSaves;
	TextMenuItem currentFolder;
	StaticArrayList<MenuItem*, 5> item;
	FS::PathString searchDir;
	FS::PathString customDir;
	bool useCustomDir{};

	static UserPathSelectView &asThis(View &view) { return static_cast<UserPathSelectView&>(view); }
};

// Derive a folder display name locally from the path/URI string instead
// of ctx.fileUriDisplayName(), which queries the SAF provider (Drive
// etc.) synchronously on the main thread and can stall opening the
// File Paths screen for seconds.
inline FS::FileString localPathDisplayName(std::string_view pathStr)
{
	auto decoded = IG::decodeUri<FS::PathString>(pathStr);
	std::string_view name{decoded};
	if(auto pos = name.rfind('/'); pos != std::string_view::npos)
		name = name.substr(pos + 1);
	if(auto pos = name.rfind(':'); pos != std::string_view::npos)
		name = name.substr(pos + 1);
	if(name.empty())
		return FS::FileString{decoded};
	// Opaque provider document IDs (e.g. Drive tree URIs) are not
	// folder names; never surface them in the UI. Callers that
	// captured the real display name at pick time use that instead.
	if(name.find_first_of("=;") != std::string_view::npos)
		return FS::FileString{"Selected Folder"};
	return FS::FileString{name};
}

inline FS::FileString userPathToDisplayName(ApplicationContext ctx, std::string_view userPathStr)
{
	if(userPathStr.size())
	{
		if(userPathStr == optionUserPathContentToken)
			return "Content Folder";
		else if(auto name = EmuApp::get(ctx).folderDisplayName(userPathStr); name.size())
			return FS::FileString{name};
		else
			return localPathDisplayName(userPathStr);
	}
	else
	{
		return "Saves Folder";
	}
}

inline auto cheatsMenuName(ApplicationContext ctx, std::string_view userPath)
{
	return std::format("Cheats: {}", std::string_view{userPathToDisplayName(ctx, userPath)});
}

inline auto patchesMenuName(ApplicationContext ctx, std::string_view userPath)
{
	return std::format("Patches: {}", std::string_view{userPathToDisplayName(ctx, userPath)});
}

inline auto palettesMenuName(ApplicationContext ctx, std::string_view userPath)
{
	return std::format("Palettes: {}", std::string_view{userPathToDisplayName(ctx, userPath)});
}

}
