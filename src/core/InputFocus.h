#pragma once

#include "core/InputHandler.h"

namespace SFE::CoreModule::InputFocus {
	// Who the input goes to, when it is not everyone (InputProvider tells every observer by default). Main thread, as the
	// input is.

	// All of it to `holder` alone from now on: a menu over everything else. What is held down at that moment is told let go to
	// the rest, so nothing goes on walking; held on past letGo it is not told pressed again.
	void take(InputObserver* holder);
	void letGo(InputObserver* holder);
	InputObserver* holder();

	// `key` alone to `holder` from now on, the rest as ever: the key that observer answers for and shares out itself. A
	// key claimed twice stays the first's.
	void claim(InputObserver* holder, InputKey key);
	void unclaim(InputObserver* holder, InputKey key);
}
