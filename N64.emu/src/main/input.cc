module system;

namespace EmuEx
{

void N64System::handleInputAction(EmuApp *, InputAction a)
{
	auto player = a.flags.deviceId;
	if(player >= 2 || a.code < 1 || a.code > 14)
		return;
	bool pushed = a.state == Input::Action::PUSHED;
	padBits[player] = setOrClearBits(padBits[player], bit(a.code - 1), pushed);
	if(pushed)
	{
		latchedBits[player] |= bit(a.code - 1);
		latchPolls[player][a.code - 1] = 3;
	}
}

void N64System::handleAnalogStickInput(KeyInfo key, float x, float y)
{
	auto player = key.flags.deviceId;
	if(player >= 2 || N64Key(key.codes[0]) != N64Key::Stick)
		return;
	touchAnalog[player] = {x, y};
}

bool N64System::handleAnalogAxisInput(int player, Input::AxisId axis, float value)
{
	if(player < 0 || player >= 2)
		return false;
	using enum Input::AxisId;
	// left stick only; right-stick/hat/trigger axes return false so
	// they keep emulating keys in imagine
	switch(axis)
	{
		case X: physAnalog[player][0] = value; return true;
		case Y: physAnalog[player][1] = value; return true;
		default: return false;
	}
}

}
