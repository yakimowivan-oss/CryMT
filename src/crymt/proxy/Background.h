// Test runs without the user's desktop (CRYMT_BACKGROUND=1 in the environment), Background.cpp.
#pragma once

// From the proxy's DllMain: starts the helper thread when the variable is set.
void BackgroundStart();
