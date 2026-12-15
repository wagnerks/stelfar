# When the graphics device is lost

A driver reset takes the device away: the Vulkan backend then says so (`rhi/GraphicsLost.h`), and from there on nothing drawn reaches the screen while the rest of the engine runs on. The engine decides nothing about it: whoever runs it asks `Render::isGraphicsLost()` after `update` and does what suits it. The game saves and starts itself anew (`src/runtime/main.cpp`); the bridge command `graphicsLost` tries that.
