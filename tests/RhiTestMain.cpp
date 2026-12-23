#include <cstdlib>

#include <gtest/gtest.h>

#include "RhiTestFixture.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Same GPU as the runtime: without these OpenGL runs on the integrated GPU of a hybrid laptop while
// Vulkan picks the discrete one, and every cross-backend comparison compares two vendors.
extern "C"
{
	__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
	__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}

namespace {
	// Direct3D's debug layer, once on, is on for every Direct3D 12 device the process makes, not only the RHI's: NVIDIA's
	// Vulkan presents through one of its own, and closing a device in the tests that make one and draw nothing on it,
	// the driver lets go of one of its resources still in flight there (CORRUPTION, at vkDestroyDevice, the device idle and Vulkan's validation
	// quiet). The layer stops on such a message by raising an exception that carries the text (0x87A, 0x87D; the text
	// in its third parameter). The RHI's own devices never stop (D3D11RHI, D3D12RHI: they tell theirs by draining, and
	// a test fails on them in TearDown), so one that reaches here is a device the RHI did not make: told as a warning
	// and gone on from, as a debugger's "continue" would. Uncaught, gtest took it for a crash in the middle of the
	// driver's call, whose locks stayed taken, and the process hung in the driver past any kill.
	LONG CALLBACK continueD3DDebugBreak(EXCEPTION_POINTERS* info) {
		const EXCEPTION_RECORD& record = *info->ExceptionRecord;
		if ((record.ExceptionCode != 0x87A && record.ExceptionCode != 0x87D) || (record.ExceptionFlags & EXCEPTION_NONCONTINUABLE)) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		const auto* text = record.NumberParameters >= 3 ? reinterpret_cast<const char*>(record.ExceptionInformation[2]) : nullptr;
		SFE::Render::RhiLog::warning("D3D debug layer, on a device not the RHI's: %s", text ? text : "(a message without its text)");
		return EXCEPTION_CONTINUE_EXECUTION;
	}
}
#endif

namespace {
	// A variable of the environment set where the caller did not choose.
	void byDefault(const char* name, const char* value) {
		if (std::getenv(name)) {
			return;
		}
#ifdef _WIN32
		_putenv_s(name, value);
#else
		setenv(name, value, 0);
#endif
	}
}

// Own entry point instead of gtest_main: the RHI's log sink has to be installed before any test runs.
int main(int argc, char** argv) {
	// Implicit layers are whatever the machine has installed: overlays and capture hooks. Every test creates and
	// destroys its own Vulkan instance and device, which a game never does, and the Overwolf hook reached through
	// FPS Monitor's layer dereferences null inside the second vkCreateDevice of a process. The tests are about the
	// RHI, so they run without them; the validation layer is enabled explicitly and stays on. Set before the loader
	// is first used, and only when the caller did not choose.
	byDefault("VK_LOADER_LAYERS_DISABLE", "~implicit~");
	// Vulkan's validation layer where the loader finds it (VulkanRHI takes it only when asked); the backend goes on
	// without it.
	byDefault("STELFORGE_VALIDATION", "1");
	// Direct3D's debug layer where Windows has it (the Graphics Tools feature); the backends go on without it.
	byDefault("SFE_D3D_DEBUG", "1");
	SFE::Render::setRhiLogSink(SFE::Render::Tests::captureRhiLog);
#ifdef _WIN32
	AddVectoredExceptionHandler(1, continueD3DDebugBreak);
#endif
	::testing::InitGoogleTest(&argc, argv);
	::testing::AddGlobalTestEnvironment(new SFE::Render::Tests::GlfwEnvironment());
	return RUN_ALL_TESTS();
}
