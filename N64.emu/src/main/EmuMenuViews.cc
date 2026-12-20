import system;
import emuex;
import imagine;
import std;

namespace EmuEx
{

using namespace IG;
using MainAppHelper = EmuAppHelperBase<MainApp>;

// Async Pacing: defined in EmuSystemTask.cc (internal names
// keep their diag prefix; shared with Saturn.emu)
void setDiagAsyncPacing(bool);
void setDiagHybridPacing(bool);

// aw-diag: menu cleanup. Diagnostic switches (RDP Sync,
// Pacing, Present Direct/Readback, Threads, VI Overlay) are
// folded away and their defaults are fixed in readConfig
// (paraLLEl async, stable 1-frame pacing, readback present,
// all threads, AA only). What remains user-facing:
// Renderer (paraLLEl-RDP default / Angrylion fallback),
// Resolution (1x/2x/4x, paraLLEl only), SSAA and VI
// filters (bd: removed, all on fixed),
// all under Video options
// (ay: moved out of the in-game menu to keep it clean). RSP and Expansion Pak
// stay in System options as escape hatches.

// perf15: Console Options removed (user decision
// 2026-12-19). The normal form is Async Pacing Hybrid
// only; the VI-side cuts live under one Fast Mode
// toggle in Video options below.
class CustomSystemActionsView : public SystemActionsView, public MainAppHelper
{
public:
	CustomSystemActionsView(ViewAttachParams attach):
		SystemActionsView{attach, true}
	{
		loadStandardItems();
	}
};

class CustomVideoOptionView : public VideoOptionView, public MainAppHelper
{
	using MainAppHelper::app;
	using MainAppHelper::system;

	TextMenuItem rendererItems[2]
	{
		{"Angrylion (fallback)", attachParams(), {.id = 0}},
		{"paraLLEl-RDP (default, Vulkan)", attachParams(), {.id = 1}},
	};

	MultiChoiceMenuItem renderer
	{
		"Renderer", attachParams(),
		MenuId{system().rendererMode},
		rendererItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().rendererMode = int(item.id.val);
				system().useAngrylion = system().rendererMode == 0;
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

	TextHeadingMenuItem parallelHeading{"paraLLEl-RDP only", attachParams()};

	// Resolution 2x/4x is Pro-only. The free package still
	// lists them (labelled Pro) so the feature is discoverable,
	// but selecting one only shows a message: returning false
	// keeps the table view open and leaves the displayed
	// selection at 1x (MenuItemTableView only calls
	// setSelected/dismiss when the item handler returns true).
	TextMenuItem resolutionItems[3]
	{
		{"1x native (default)", attachParams(), {.id = 0}},
		{isProPackage() ? "2x (High-end)" : "2x (Pro, High-end)", attachParams(), {.id = 1}},
		{isProPackage() ? "4x (High-end)" : "4x (Pro, High-end)", attachParams(), {.id = 2}},
	};

	MultiChoiceMenuItem resolution
	{
		"Resolution", attachParams(),
		MenuId{system().vkUpscaleMode},
		resolutionItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e) -> bool
			{
				if(item.id.val != 0 && !isProPackage())
				{
					showProFeatureDialog(app(), attachParams(), "2x/4x resolution");
					return false;
				}
				system().sessionOptionSet();
				system().vkUpscaleMode = int(item.id.val);
				system().refreshFastModeDefault();
				app().promptSystemReloadDueToSetOption(attachParams(), e);
				return true;
			}
		}
	};

	// SSAA is Pro-only like Resolution 2x/4x (it renders
	// internally at 2x), with the same free-package
	// behaviour: listed and labelled Pro, selecting it
	// only shows a message and leaves the selection Off.
	TextMenuItem ssaaItems[2]
	{
		{"Off (default)", attachParams(), {.id = 0}},
		{isProPackage() ? "On (2x render, same output)" : "On (Pro, 2x render, same output)", attachParams(), {.id = 1}},
	};

	MultiChoiceMenuItem ssaa
	{
		"SSAA", attachParams(),
		MenuId{system().vkSsaaMode},
		ssaaItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e) -> bool
			{
				if(item.id.val != 0 && !isProPackage())
				{
					showProFeatureDialog(app(), attachParams(), "SSAA");
					return false;
				}
				system().sessionOptionSet();
				system().vkSsaaMode = int(item.id.val);
				system().refreshFastModeDefault();
				app().promptSystemReloadDueToSetOption(attachParams(), e);
				return true;
			}
		}
	};

	// Async Pacing, Hybrid default (adopted 2026-12-19 after
	// on-device A/B): Hybrid drops only the wait-for-present
	// and keeps catch-up frames, so motion smooths out while
	// audio tempo stays realtime; Full also forgives the
	// lateness debt (smoothest, but audio can slow down in
	// heavy paraLLEl-RDP scenes). Selecting applies
	// immediately, no reload needed; non-default is
	// persisted (key 321, see writeConfig).
	TextMenuItem asyncPacingItems[3]
	{
		{"Off", attachParams(), {.id = 0}},
		{"Hybrid (default)", attachParams(), {.id = 1}},
		{"Full (smoothest)", attachParams(), {.id = 2}},
	};

	MultiChoiceMenuItem asyncPacingItem
	{
		"Async Pacing", attachParams(),
		MenuId{system().asyncPacingMode},
		asyncPacingItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().asyncPacingMode = int(item.id.val);
				setDiagAsyncPacing(system().asyncPacingMode == 2);
				setDiagHybridPacing(system().asyncPacingMode == 1);
			}
		}
	};

	// Fast Mode (perf15): On enables VI filters off
	// only, at every resolution (perf20; VI Skip
	// flickers and stays off). Render Skip / Draw Cap
	// were removed in perf21 (user decision
	// 2026-12-19). perf23 makes it tri-state: Auto
	// (default; filters off for Resolution 2x/4x and
	// SSAA, normal at plain 1x), On (always filters
	// off), Off (always normal). Existing explicit
	// On/Off values are respected; unset means Auto.
	// Async Pacing is a separate user setting and is
	// not touched.
	TextMenuItem fastModeItems[3]
	{
		{"Auto (2x/4x/SSAA)", attachParams(), {.id = 0}},
		{"On (less accurate, reload)", attachParams(), {.id = 1}},
		{"Off", attachParams(), {.id = 2}},
	};

	MultiChoiceMenuItem fastModeItem
	{
		"Fast Mode", attachParams(),
		MenuId{system().fastModeSetting < 0 ? 0 : system().fastModeSetting == 1 ? 1 : 2},
		fastModeItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().fastModeSetting = item.id.val == 0 ? -1 : item.id.val == 1 ? 1 : 0;
				system().refreshFastModeDefault();
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

public:
	CustomVideoOptionView(ViewAttachParams attach, EmuVideoLayer &layer):
		VideoOptionView{attach, layer, true}
	{
		loadStockItems();
		item.emplace_back(&renderer);
		item.emplace_back(&parallelHeading);
		item.emplace_back(&resolution);
		item.emplace_back(&ssaa);
		item.emplace_back(&asyncPacingItem);
		item.emplace_back(&fastModeItem);
	}
};

class CustomSystemOptionView : public SystemOptionView, public MainAppHelper
{
	using MainAppHelper::app;
	using MainAppHelper::system;

	TextMenuItem rspItems[2]
	{
		{"Parallel (default)", attachParams(), {.id = 0}},
		{"CXD4 LLE (fallback)", attachParams(), {.id = 1}},
	};

	MultiChoiceMenuItem rsp
	{
		"RSP", attachParams(),
		MenuId{system().rspMode},
		rspItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().rspMode = int(item.id.val);
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

	TextMenuItem cpuItems[3]
	{
		{"Auto (default)", attachParams(), {.id = 0}},
		{"Dynarec (fastest)", attachParams(), {.id = 1}},
		{"Interpreter (homebrew)", attachParams(), {.id = 2}},
	};

	MultiChoiceMenuItem cpu
	{
		"CPU Core", attachParams(),
		MenuId{system().cpuMode},
		cpuItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().cpuMode = int(item.id.val);
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

	TextMenuItem extraMemItems[2]
	{
		{"Enabled (default)", attachParams(), {.id = 0}},
		{"Disabled (faster, breaks Pak games)", attachParams(), {.id = 1}},
	};

	MultiChoiceMenuItem extraMem
	{
		"Expansion Pak", attachParams(),
		MenuId{system().disableExtraMem ? 1 : 0},
		extraMemItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().disableExtraMem = item.id.val == 1;
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

public:
	CustomSystemOptionView(ViewAttachParams attach):
		SystemOptionView{attach, true}
	{
		item.emplace_back(&rsp);
		item.emplace_back(&cpu);
		item.emplace_back(&extraMem);
		loadStockItems();
	}
};

std::unique_ptr<View> EmuApp::makeCustomView(ViewAttachParams attach, ViewID id)
{
	switch(id)
	{
		case ViewID::SYSTEM_ACTIONS: return std::make_unique<CustomSystemActionsView>(attach);
		case ViewID::SYSTEM_OPTIONS: return std::make_unique<CustomSystemOptionView>(attach);
		case ViewID::VIDEO_OPTIONS: return std::make_unique<CustomVideoOptionView>(attach, videoLayer);
		default: return nullptr;
	}
}

}
