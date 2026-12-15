import system;
import emuex;
import imagine;
import std;

namespace EmuEx
{

using namespace IG;
using MainAppHelper = EmuAppHelperBase<MainApp>;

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
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().rendererMode = int(item.id.val);
				system().useAngrylion = system().rendererMode == 0;
			}
		}
	};

	TextHeadingMenuItem parallelHeading{"paraLLEl-RDP only", attachParams()};

	TextMenuItem resolutionItems[3]
	{
		{"1x native (default)", attachParams(), {.id = 0}},
		{"2x (High-end)", attachParams(), {.id = 1}},
		{"4x (High-end)", attachParams(), {.id = 2}},
	};

	MultiChoiceMenuItem resolution
	{
		"Resolution", attachParams(),
		MenuId{system().vkUpscaleMode},
		resolutionItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().vkUpscaleMode = int(item.id.val);
			}
		}
	};

	TextMenuItem ssaaItems[2]
	{
		{"Off (default)", attachParams(), {.id = 0}},
		{"On (2x render, same output)", attachParams(), {.id = 1}},
	};

	MultiChoiceMenuItem ssaa
	{
		"SSAA", attachParams(),
		MenuId{system().vkSsaaMode},
		ssaaItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().vkSsaaMode = int(item.id.val);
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
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().rspMode = int(item.id.val);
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
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().cpuMode = int(item.id.val);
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
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &)
			{
				system().disableExtraMem = item.id.val == 1;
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
