// MicroShock's dongle plug-in (DonglePlugin.cpp, compiled here unchanged from MicroShock's source) hands each
// controller it connects to MicroShock: a mouse-and-keyboard controller's settings link, Joy-Cons and DualSenses as gamepads, Switch 2 controllers.
// Here DualSenses, Joy-Cons and Pro Controllers, the first Switch's and Switch 2's, become virtual USB controllers
// (VirtualPads.cpp). The rest do nothing:
// a mouse-and-keyboard controller still works as one, the helper itself typing what it sends.
#include "DongleJoycon.h"
#include "DongleJoycon2.h"
#include "OnboardLink.h"

namespace JSM::Onboard
{
Device AttachExternal(ExternalLink)
{
	return 0;
}
void DetachExternal(Device)
{
}
void ExternalInput(Device, const uint8_t *, size_t)
{
}
} // namespace JSM::Onboard

namespace JSM::Dongle::Joycon
{
// As MicroShock's: it names the controller in the list
uint16_t ProductFromName(const std::string &name)
{
	if (name.find("Joy-Con (L)") != std::string::npos)
		return PID_JOYCON_L;
	if (name.find("Joy-Con (R)") != std::string::npos)
		return PID_JOYCON_R;
	if (name.find("Pro Controller") != std::string::npos)
		return PID_PRO;
	return 0;
}
} // namespace JSM::Dongle::Joycon
