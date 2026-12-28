#pragma once

namespace SFE::CoreModule {
	class Core {
	public:
		Core() = default;
		~Core();

		void update(float dt);
		void init();
		// The world -- the registry and the systems -- as an empty one is: what the engine hears of its entities by. In
		// init, and for each world made after one was taken down (endWorld). Main thread.
		void beginWorld();
		// Every system and entity gone, the last made first. The device idle and used from this thread.
		void endWorld();
		void shutdown();

	private:
		bool mShutdown = false;
	};
}

