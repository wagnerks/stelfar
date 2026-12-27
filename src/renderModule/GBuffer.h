#pragma once

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The G-buffer's depth: 32 bits of float, reversed (0 far, SFE_SCENE_CLIP), with a stencil. Whatever takes it as its
	// depth attachment declares it so (FinalDepthTargets), clip depth 0..1 as it is (clipZeroToOne).
	constexpr TextureFormat kGBufferDepthFormat = TextureFormat::DEPTH32F_STENCIL8;

	// Its albedo, and its roughness in the alpha: eight bits each, the colour's as the eye tells them apart (sRGB), read and
	// written linear.
	constexpr TextureFormat kGBufferAlbedoFormat = TextureFormat::SRGB8_ALPHA8;

	// The G-buffer's targets as GeometryPass makes them, in order: material (RGBA8), normal (RGBA16F), albedo
	// (kGBufferAlbedoFormat), velocity and emissive (RGBA16F), depth (kGBufferDepthFormat; its stencil GeometryPass's, for a material drawn in rounds), and
	// the rate image where the device has one (GeometryPass::updateShadingRate). A pass drawing into it after
	// GeometryPass loads them (`load`); every pipeline drawing into it writes all five (sfe_gbuffer_surface.glsl).
	inline RenderPassDesc gBufferPassDesc(const bool load) {
		const auto op = load ? AttachmentLoadOp::Load : AttachmentLoadOp::Clear;
		RenderPassDesc desc;
		desc.colorAttachmentCount = 5;
		desc.colorAttachments[0] = { op, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 1.f }, TextureFormat::RGBA8 };
		desc.colorAttachments[1] = { op, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 1.f }, TextureFormat::RGBA16F };
		desc.colorAttachments[2] = { op, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 1.f }, kGBufferAlbedoFormat };
		desc.colorAttachments[3] = { op, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RGBA16F };
		desc.colorAttachments[4] = { op, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RGBA16F };
		desc.hasDepthStencil = true;
		desc.depthAttachment = { op, AttachmentStoreOp::Store, 0.f, 0, true, kGBufferDepthFormat };
		desc.depthAttachment.clipZeroToOne = true;
		desc.shadingRate = true;
		return desc;
	}
}
