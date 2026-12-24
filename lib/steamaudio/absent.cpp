// Steam Audio's stand-in where the engine has no library of it (src/CMakeLists.txt): what the engine calls of it, each
// call failing as the library's own does when it cannot start. Nothing is ever made, so the rest is never reached.
#include <phonon.h>

IPLerror IPLCALL iplContextCreate(IPLContextSettings*, IPLContext*) {
	return IPL_STATUS_INITIALIZATION;
}

void IPLCALL iplContextRelease(IPLContext*) {}

IPLVector3 IPLCALL iplCalculateRelativeDirection(IPLContext, IPLVector3, IPLVector3, IPLVector3, IPLVector3) {
	return { 0.f, 0.f, -1.f };
}

void IPLCALL iplAirAbsorptionCalculate(IPLContext, IPLVector3, IPLVector3, IPLAirAbsorptionModel*, IPLfloat32* airAbsorption) {
	for (int band = 0; band < IPL_NUM_BANDS; ++band) {
		airAbsorption[band] = 1.f;
	}
}

IPLerror IPLCALL iplHRTFCreate(IPLContext, IPLAudioSettings*, IPLHRTFSettings*, IPLHRTF*) {
	return IPL_STATUS_INITIALIZATION;
}

void IPLCALL iplHRTFRelease(IPLHRTF*) {}

IPLerror IPLCALL iplBinauralEffectCreate(IPLContext, IPLAudioSettings*, IPLBinauralEffectSettings*, IPLBinauralEffect*) {
	return IPL_STATUS_INITIALIZATION;
}

void IPLCALL iplBinauralEffectRelease(IPLBinauralEffect*) {}

void IPLCALL iplBinauralEffectReset(IPLBinauralEffect) {}

IPLAudioEffectState IPLCALL iplBinauralEffectApply(IPLBinauralEffect, IPLBinauralEffectParams*, IPLAudioBuffer*, IPLAudioBuffer*) {
	return IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
}

IPLerror IPLCALL iplDirectEffectCreate(IPLContext, IPLAudioSettings*, IPLDirectEffectSettings*, IPLDirectEffect*) {
	return IPL_STATUS_INITIALIZATION;
}

void IPLCALL iplDirectEffectRelease(IPLDirectEffect*) {}

void IPLCALL iplDirectEffectReset(IPLDirectEffect) {}

IPLAudioEffectState IPLCALL iplDirectEffectApply(IPLDirectEffect, IPLDirectEffectParams*, IPLAudioBuffer*, IPLAudioBuffer*) {
	return IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
}
