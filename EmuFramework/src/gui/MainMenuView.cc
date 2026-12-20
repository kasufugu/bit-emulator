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

#include <emuframework/MainMenuView.hh>
#include <emuframework/TouchConfigView.hh>
#include <emuframework/FilePicker.hh>
#include <emuframework/BundledGamesView.hh>
#include <emuframework/CreditsView.hh>
#include <emuframework/FilePathOptionView.hh>
#include "FrameTimingView.hh"
#include "RecentContentView.hh"
#include "InputManagerView.hh"
#include <emuframework/EmuApp.hh>
import imagine;

namespace EmuEx
{

constexpr SystemLogger log{"AppMenus"};

class OptionCategoryView : public TableView, public EmuAppHelper
{
public:
	OptionCategoryView(ViewAttachParams attach);

	void onShow() override
	{
		TableView::onShow();
		// item count depends on Menu Detail (Frame Timing is hidden in
		// Simple), which may have changed in GUI Options since this
		// view was last shown
		place();
	}

protected:
	TextMenuItem subConfig[7];
};

static void onScanStatus(EmuApp &app, BluetoothScanState status, int arg);

template <class ViewT>
static void handledFailedBTAdapterInit(ViewT& view, [[maybe_unused]] ViewAttachParams attach, [[maybe_unused]] const Input::Event& e)
{
	view.app().postErrorMessage("Unable to initialize Bluetooth adapter");
	if constexpr(Config::Bluetooth::driver == Config::Bluetooth::Driver::Btstack)
	{
		if(!FS::exists("/var/lib/dpkg/info/ch.ringwald.btstack.list"))
		{
			view.pushAndShowModal(std::make_unique<YesNoAlertView>(attach, "BTstack not found, open Cydia and install?",
				YesNoAlertView::Delegates
				{
					.onYes = [](View &v){ v.appContext().openURL("cydia://package/ch.ringwald.btstack"); }
				}), e, false);
		}
	}
}

MainMenuView::MainMenuView(ViewAttachParams attach, bool customMenu):
	TableView{AppMeta::mainViewName, attach, item},
	loadGame
	{
		"Open Content", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(FilePicker::forLoading(attachParams(), e), e, false);
		}
	},
	library
	{
		"Library", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<RecentContentView>(app().recentContent,
				RecentContentView::Mode::Library), e);
		}
	},
	systemActions
	{
		"System Actions", attach,
		[this](const Input::Event &e)
		{
			if(!system().hasContent())
				return;
			pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::SYSTEM_ACTIONS), e);
		}
	},
	recentGames
	{
		"Recent Content", attach,
		[this](const Input::Event &e)
		{
			if(app().recentContent.size())
			{
				pushAndShow(makeView<RecentContentView>(app().recentContent), e);
			}
		}
	},
	bundledGames
	{
		"Bundled Content", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<BundledGamesView>(), e);
		}
	},
	backup
	{
		"Backup", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<BackupOptionView>(), e);
		}
	},
	options
	{
		"Options", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<OptionCategoryView>(), e);
		}
	},
	onScreenInputManager
	{
		"On-screen Input Setup", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<TouchConfigView>(app().defaultVController()), e);
		}
	},
	inputManager
	{
		"Key/Gamepad Input Setup", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<InputManagerView>(app().inputManager), e);
		}
	},
	benchmark
	{
		"Benchmark Content", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(FilePicker::forBenchmarking(attachParams(), e), e, false);
		}
	},
	scanWiimotes
	{
		"Scan for Wiimotes/iCP/JS1", attach,
		[this](const Input::Event &e)
		{
			app().bluetoothAdapter.openDefault();
			if(app().bluetoothAdapter.isOpen())
			{
				if(Bluetooth::scanForDevices(appContext(), app().bluetoothAdapter,
					[this](BluetoothAdapter &, BluetoothScanState status, int arg)
					{
						onScanStatus(app(), status, arg);
					}))
				{
					app().postMessage(4, false, "Starting Scan...\n(see website for device-specific help)");
				}
				else
				{
					app().postMessage(1, false, "Still scanning");
				}
			}
			else
			{
				handledFailedBTAdapterInit(*this, attachParams(), e);
			}
			postDraw();
		}
	},
	bluetoothDisconnect
	{
		"Disconnect Bluetooth", attach,
		[this](const Input::Event &e)
		{
			auto devConnected = Bluetooth::devsConnected(appContext());
			if(devConnected)
			{
				pushAndShowModal(makeView<YesNoAlertView>(std::format("Really disconnect {} Bluetooth device(s)?", devConnected),
					YesNoAlertView::Delegates{.onYes = [this]{ app().closeBluetoothConnections(); }}), e);
			}
		}
	},
	acceptPS3ControllerConnection
	{
		"Scan for PS3 Controller", attach,
		[this](const Input::Event &e)
		{
			app().bluetoothAdapter.openDefault();
			if(app().bluetoothAdapter.isOpen())
			{
				app().postMessage(4, "Prepare to push the PS button");
				auto startedScan = Bluetooth::listenForDevices(appContext(), app().bluetoothAdapter,
					[this](BluetoothAdapter&, BluetoothScanState status, int arg)
					{
						switch(status)
						{
							case BluetoothScanState::InitFailed:
							{
								app().postErrorMessage(Config::envIsLinux ? 8 : 2,
									Config::envIsLinux ?
										"Unable to register server, make sure this executable has cap_net_bind_service enabled and bluetoothd isn't running" :
										"Bluetooth setup failed");
								break;
							}
							case BluetoothScanState::Complete:
							{
								app().postMessage(4, "Push the PS button on your controller\n(see website for pairing help)");
								break;
							}
							default: onScanStatus(app(), status, arg);
						}
					});
				if(!startedScan)
				{
					app().postMessage(1, "Still scanning");
				}
			}
			else
			{
				handledFailedBTAdapterInit(*this, attachParams(), e);
			}
			postDraw();
		}
	},
	about
	{
		"About", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<CreditsView>(AppMeta::creditsViewStr), e);
		}
	},
	exitApp
	{
		"Exit", attach,
		[this]()
		{
			appContext().exit();
		}
	}
{
	if(!customMenu)
	{
		reloadItems();
	}
	lastVisibilityKey = int(app().menuDetail.value());
}

static void onScanStatus(EmuApp &app, BluetoothScanState status, int arg)
{
	switch(status)
	{
		case BluetoothScanState::InitFailed:
		{
			if(Config::envIsIOS)
			{
				app.postErrorMessage("BTstack power on failed, make sure the iOS Bluetooth stack is not active");
			}
			break;
		}
		case BluetoothScanState::Failed:
		{
			app.postErrorMessage("Scan failed");
			break;
		}
		case BluetoothScanState::NoDevs:
		{
			app.postMessage("No devices found");
			break;
		}
		case BluetoothScanState::Processing:
		{
			app.postMessage(2, 0, std::format("Checking {} device(s)...", arg));
			break;
		}
		case BluetoothScanState::NameFailed:
		{
			app.postErrorMessage("Failed reading a device name");
			break;
		}
		case BluetoothScanState::Complete:
		{
			int devs = Bluetooth::pendingDevs();
			if(devs)
			{
				app.postMessage(2, 0, std::format("Connecting to {} device(s)...", devs));
				Bluetooth::connectPendingDevs(app.bluetoothAdapter);
			}
			else
			{
				app.postMessage("Scan complete, no recognized devices");
			}
			break;
		}
		case BluetoothScanState::Cancelled: break;
		/*case BluetoothScanState::SocketOpenFailed:
		{
			app.postErrorMessage("Failed opening a Bluetooth connection");
		}*/
	}
};

void MainMenuView::onShow()
{
	TableView::onShow();
	int visibilityKey = int(app().menuDetail.value());
	if(visibilityKey != lastVisibilityKey)
	{
		lastVisibilityKey = visibilityKey;
		reloadItems();
		place();
	}
	log.info("refreshing main menu state");
	recentGames.setActive(app().recentContent.size());
	systemActions.setActive(system().hasContent());
	bluetoothDisconnect.setActive(Bluetooth::devsConnected(appContext()));
}

void MainMenuView::loadFileBrowserItems()
{
	item.emplace_back(&library);
	item.emplace_back(&recentGames);
	item.emplace_back(&loadGame);
	if(AppMeta::hasBundledGames() && app().showsBundledGames)
	{
		item.emplace_back(&bundledGames);
	}
}

void MainMenuView::loadStandardItems()
{
	// Backup sits on the home menu just above Options (Library ->
	// Recent Content -> Open Content -> ... -> Key/Gamepad Input
	// Setup -> Backup -> Options) and stays visible at every Menu
	// Detail level, including Simple: with saves in the app
	// folder by default, backing them up to a folder of choice
	// is a core action, not a rarely used option.
	item.emplace_back(&systemActions);
	item.emplace_back(&onScreenInputManager);
	item.emplace_back(&inputManager);
	item.emplace_back(&backup);
	item.emplace_back(&options);
	if(used(scanWiimotes) && app().showsBluetoothScan)
	{
		item.emplace_back(&scanWiimotes);
		if(used(acceptPS3ControllerConnection))
			item.emplace_back(&acceptPS3ControllerConnection);
		item.emplace_back(&bluetoothDisconnect);
	}
	if(!app().showSimpleUI())
		item.emplace_back(&benchmark);
	item.emplace_back(&about);
	item.emplace_back(&exitApp);
}

void MainMenuView::reloadItems()
{
	item.clear();
	loadFileBrowserItems();
	loadStandardItems();
}

OptionCategoryView::OptionCategoryView(ViewAttachParams attach):
	TableView
	{
		"Options",
		attach,
		[this](ItemMessage msg) -> ItemReply
		{
			return msg.visit(overloaded
			{
				[&](const ItemsMessage&) -> ItemReply { return (AppMeta::hasGooglePlayStoreFeatures ? std::size(subConfig) : std::size(subConfig)-1) - (!app().showSimpleUI() ? 0 : 1); },
				[&](const GetItemMessage& m) -> ItemReply { return &subConfig[m.idx + (!app().showSimpleUI() ? 0 : 1)]; },
			});
		}
	},
	subConfig
	{
		{
			"Frame Timing", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(makeView<FrameTimingView>(), e);
			}
		},
		{
			"Video", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::VIDEO_OPTIONS), e);
			}
		},
		{
			"Audio", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::AUDIO_OPTIONS), e);
			}
		},
		{
			"System", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::SYSTEM_OPTIONS), e);
			}
		},
		{
			"File Paths", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::FILE_PATH_OPTIONS), e);
			}
		},
		{
			"GUI", attach,
			[this](const Input::Event &e)
			{
				pushAndShow(app().makeView(attachParams(), EmuApp::ViewID::GUI_OPTIONS), e);
			}
		}
	}
{
	if(AppMeta::hasGooglePlayStoreFeatures)
	{
		subConfig[lastIndex(subConfig)] =
		{
			"Beta Testing Opt-in/out", attach,
			[this]()
			{
				appContext().openURL(std::format("https://play.google.com/apps/testing/{}", ApplicationMeta::id));
			}
		};
	}
}

}
