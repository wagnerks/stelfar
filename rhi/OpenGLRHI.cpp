#include <rhi/OpenGLRHI.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include <glad/glad.h> // should be included before GLFW
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>


#include "rhi/RhiLog.h"
#include "rhi/RhiReadback.h"
#include "rhi/SpirvCompiler.h"

#include <mutex>
#include <stacktrace>
#include <string>
#include <unordered_set>

namespace {
	// A uniform of a texture's (1) or an image's (2) type, one that takes a unit of that kind (OpenGLRHI::bindUnits); 0 for
	// any other.
	int unitKindOfType(const GLenum type) {
		switch (type) {
		case GL_SAMPLER_1D: case GL_SAMPLER_2D: case GL_SAMPLER_3D: case GL_SAMPLER_CUBE: case GL_SAMPLER_1D_SHADOW:
		case GL_SAMPLER_2D_SHADOW: case GL_SAMPLER_1D_ARRAY: case GL_SAMPLER_2D_ARRAY: case GL_SAMPLER_1D_ARRAY_SHADOW:
		case GL_SAMPLER_2D_ARRAY_SHADOW: case GL_SAMPLER_2D_MULTISAMPLE: case GL_SAMPLER_2D_MULTISAMPLE_ARRAY:
		case GL_SAMPLER_CUBE_SHADOW: case GL_SAMPLER_BUFFER: case GL_SAMPLER_2D_RECT: case GL_SAMPLER_2D_RECT_SHADOW:
		case GL_SAMPLER_CUBE_MAP_ARRAY: case GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW:
		case GL_INT_SAMPLER_1D: case GL_INT_SAMPLER_2D: case GL_INT_SAMPLER_3D: case GL_INT_SAMPLER_CUBE:
		case GL_INT_SAMPLER_1D_ARRAY: case GL_INT_SAMPLER_2D_ARRAY: case GL_INT_SAMPLER_2D_MULTISAMPLE:
		case GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY: case GL_INT_SAMPLER_BUFFER: case GL_INT_SAMPLER_2D_RECT:
		case GL_INT_SAMPLER_CUBE_MAP_ARRAY:
		case GL_UNSIGNED_INT_SAMPLER_1D: case GL_UNSIGNED_INT_SAMPLER_2D: case GL_UNSIGNED_INT_SAMPLER_3D:
		case GL_UNSIGNED_INT_SAMPLER_CUBE: case GL_UNSIGNED_INT_SAMPLER_1D_ARRAY: case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
		case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE: case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY:
		case GL_UNSIGNED_INT_SAMPLER_BUFFER: case GL_UNSIGNED_INT_SAMPLER_2D_RECT: case GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY:
			return 1;
		case GL_IMAGE_1D: case GL_IMAGE_2D: case GL_IMAGE_3D: case GL_IMAGE_2D_RECT: case GL_IMAGE_CUBE: case GL_IMAGE_BUFFER:
		case GL_IMAGE_1D_ARRAY: case GL_IMAGE_2D_ARRAY: case GL_IMAGE_CUBE_MAP_ARRAY: case GL_IMAGE_2D_MULTISAMPLE:
		case GL_IMAGE_2D_MULTISAMPLE_ARRAY:
		case GL_INT_IMAGE_1D: case GL_INT_IMAGE_2D: case GL_INT_IMAGE_3D: case GL_INT_IMAGE_2D_RECT: case GL_INT_IMAGE_CUBE:
		case GL_INT_IMAGE_BUFFER: case GL_INT_IMAGE_1D_ARRAY: case GL_INT_IMAGE_2D_ARRAY: case GL_INT_IMAGE_CUBE_MAP_ARRAY:
		case GL_INT_IMAGE_2D_MULTISAMPLE: case GL_INT_IMAGE_2D_MULTISAMPLE_ARRAY:
		case GL_UNSIGNED_INT_IMAGE_1D: case GL_UNSIGNED_INT_IMAGE_2D: case GL_UNSIGNED_INT_IMAGE_3D:
		case GL_UNSIGNED_INT_IMAGE_2D_RECT: case GL_UNSIGNED_INT_IMAGE_CUBE: case GL_UNSIGNED_INT_IMAGE_BUFFER:
		case GL_UNSIGNED_INT_IMAGE_1D_ARRAY: case GL_UNSIGNED_INT_IMAGE_2D_ARRAY: case GL_UNSIGNED_INT_IMAGE_CUBE_MAP_ARRAY:
		case GL_UNSIGNED_INT_IMAGE_2D_MULTISAMPLE: case GL_UNSIGNED_INT_IMAGE_2D_MULTISAMPLE_ARRAY:
			return 2;
		default:
			return 0;
		}
	}

	// Said once for each entry point: OpenGL asked of on a thread with no context of ours current. The device has a thread
	// of its own once the engine runs (its render thread), and a call from any other does nothing: the picture lacks what
	// it made. The calls that led there with it, to find the caller by.
	void noContext(const char* what) {
		static std::mutex mutex;
		static std::unordered_set<const char*> said;
		{
			std::lock_guard lock(mutex);
			if (!said.insert(what).second) {
				return;
			}
		}
		const auto trace = std::to_string(std::stacktrace::current(1, 10));
		SFE::Render::RhiLog::error("OpenGLRHI::%s called on a thread with no OpenGL context current: nothing done. From:\n%s",
			what, trace.c_str());
	}
}

// At an entry point that calls OpenGL at once (not one that records into a list): the calling thread has a context.
#define SFE_GL_CONTEXT_HERE(what) \
	do { \
		if (!glfwGetCurrentContext()) { \
			noContext(what); \
		} \
	} while (false)

namespace SFE::Render
{
	namespace {
		// Where GL is as it runs the commands, for its diagnostics (glDebugCallback): the pass's first target by its name
		// (TextureDesc::debugName) and the pipeline last put on by its shaders (pipelineLabel). GL is its context's thread's.
		const char* g_glTarget = nullptr;
		const char* g_glPipeline = nullptr;
	}

	static GLenum ToGLAttachmentFormat(TextureFormat f)
	{
		switch (f) {
		case TextureFormat::DEPTH_COMPONENT16:
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F:
			return GL_DEPTH_ATTACHMENT;
		case TextureFormat::DEPTH24_STENCIL8:
		case TextureFormat::DEPTH32F_STENCIL8:
			return GL_DEPTH_STENCIL_ATTACHMENT;
		default:
			return GL_COLOR_ATTACHMENT0; // fallback
		}
	}

	static GLint ToGLInternalFormat(TextureFormat f)
	{
		switch (f) {
		case TextureFormat::BC4_UNORM: return GL_COMPRESSED_RED_RGTC1;
		case TextureFormat::BC7_UNORM: return GL_COMPRESSED_RGBA_BPTC_UNORM;
		case TextureFormat::BC7_SRGB: return GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
		case TextureFormat::R8: return GL_R8;
		case TextureFormat::R8_SNORM: return GL_R8_SNORM;
		case TextureFormat::R16: return GL_R16;
		case TextureFormat::R16_SNORM: return GL_R16_SNORM;

		case TextureFormat::RG8: return GL_RG8;
		case TextureFormat::RG8_SNORM: return GL_RG8_SNORM;
		case TextureFormat::RG16: return GL_RG16;
		case TextureFormat::RG16_SNORM: return GL_RG16_SNORM;

		case TextureFormat::R3_G3_B2: return GL_R3_G3_B2;
		case TextureFormat::RGB4: return GL_RGB4;
		case TextureFormat::RGB5: return GL_RGB5;
		case TextureFormat::RGB8: return GL_RGB8;
		case TextureFormat::RGB8_SNORM: return GL_RGB8_SNORM;
		case TextureFormat::RGB10: return GL_RGB10;
		case TextureFormat::RGB12: return GL_RGB12;
		case TextureFormat::RGB16_SNORM: return GL_RGB16_SNORM;

		case TextureFormat::RGBA2: return GL_RGBA2;
		case TextureFormat::RGBA4: return GL_RGBA4;
		case TextureFormat::RGB5_A1: return GL_RGB5_A1;
		case TextureFormat::RGBA8: return GL_RGBA8;
		case TextureFormat::RGBA8_SNORM: return GL_RGBA8_SNORM;
		case TextureFormat::RGB10_A2: return GL_RGB10_A2;
		case TextureFormat::RGB10_A2UI: return GL_RGB10_A2UI;
		case TextureFormat::RGBA12: return GL_RGBA12;
		case TextureFormat::RGBA16: return GL_RGBA16;

		case TextureFormat::SRGB8: return GL_SRGB8;
		case TextureFormat::SRGB8_ALPHA8: return GL_SRGB8_ALPHA8;

		case TextureFormat::R16F: return GL_R16F;
		case TextureFormat::RG16F: return GL_RG16F;
		case TextureFormat::RGB16F: return GL_RGB16F;
		case TextureFormat::RGBA16F: return GL_RGBA16F;

		case TextureFormat::R32F: return GL_R32F;
		case TextureFormat::RG32F: return GL_RG32F;
		case TextureFormat::RGB32F: return GL_RGB32F;
		case TextureFormat::RGBA32F: return GL_RGBA32F;

		case TextureFormat::R11F_G11F_B10F: return GL_R11F_G11F_B10F;
		case TextureFormat::RGB9_E5: return GL_RGB9_E5;

		case TextureFormat::R8I: return GL_R8I;
		case TextureFormat::R8UI: return GL_R8UI;
		case TextureFormat::R16I: return GL_R16I;
		case TextureFormat::R16UI: return GL_R16UI;
		case TextureFormat::R32I: return GL_R32I;
		case TextureFormat::R32UI: return GL_R32UI;

		case TextureFormat::RG8I: return GL_RG8I;
		case TextureFormat::RG8UI: return GL_RG8UI;
		case TextureFormat::RG16I: return GL_RG16I;
		case TextureFormat::RG16UI: return GL_RG16UI;
		case TextureFormat::RG32I: return GL_RG32I;
		case TextureFormat::RG32UI: return GL_RG32UI;

		case TextureFormat::RGB8I: return GL_RGB8I;
		case TextureFormat::RGB8UI: return GL_RGB8UI;
		case TextureFormat::RGB16I: return GL_RGB16I;
		case TextureFormat::RGB16UI: return GL_RGB16UI;
		case TextureFormat::RGB32I: return GL_RGB32I;
		case TextureFormat::RGB32UI: return GL_RGB32UI;

		case TextureFormat::RGBA8I: return GL_RGBA8I;
		case TextureFormat::RGBA8UI: return GL_RGBA8UI;
		case TextureFormat::RGBA16I: return GL_RGBA16I;
		case TextureFormat::RGBA16UI: return GL_RGBA16UI;
		case TextureFormat::RGBA32I: return GL_RGBA32I;
		case TextureFormat::RGBA32UI: return GL_RGBA32UI;

		case TextureFormat::DEPTH_COMPONENT16: return GL_DEPTH_COMPONENT16;
		// Float depth, as Vulkan: it has no 32-bit unorm depth and maps both to D32_SFLOAT. Integer depth
		// here resolved different depth differences than Vulkan, so shadow and z-tests disagreed.
		case TextureFormat::DEPTH_COMPONENT24: return GL_DEPTH_COMPONENT32F;
		case TextureFormat::DEPTH_COMPONENT32: return GL_DEPTH_COMPONENT32F;
		case TextureFormat::DEPTH_COMPONENT32F: return GL_DEPTH_COMPONENT32F;
		case TextureFormat::DEPTH24_STENCIL8:	return GL_DEPTH24_STENCIL8;
		case TextureFormat::DEPTH32F_STENCIL8:	return GL_DEPTH32F_STENCIL8;

		default:
			return GL_RGBA8;
		}
	}

	static GLenum ToGLFormat(TextureFormat f)
	{
		// An integer texture's pixels are integers (GL_*_INTEGER): GL refuses GL_RED..GL_RGBA with an integer internal
		// format, and the texture is left with no storage.
		switch (f) {
		case TextureFormat::R8I:
		case TextureFormat::R8UI:
		case TextureFormat::R16I:
		case TextureFormat::R16UI:
		case TextureFormat::R32I:
		case TextureFormat::R32UI:
			return GL_RED_INTEGER;
		case TextureFormat::RG8I:
		case TextureFormat::RG8UI:
		case TextureFormat::RG16I:
		case TextureFormat::RG16UI:
		case TextureFormat::RG32I:
		case TextureFormat::RG32UI:
			return GL_RG_INTEGER;
		case TextureFormat::RGB8I:
		case TextureFormat::RGB8UI:
		case TextureFormat::RGB16I:
		case TextureFormat::RGB16UI:
		case TextureFormat::RGB32I:
		case TextureFormat::RGB32UI:
			return GL_RGB_INTEGER;
		case TextureFormat::RGB10_A2UI:
		case TextureFormat::RGBA8I:
		case TextureFormat::RGBA8UI:
		case TextureFormat::RGBA16I:
		case TextureFormat::RGBA16UI:
		case TextureFormat::RGBA32I:
		case TextureFormat::RGBA32UI:
			return GL_RGBA_INTEGER;
		default:
			break;
		}
		switch (f) {
		case TextureFormat::R8:
		case TextureFormat::R8_SNORM:
		case TextureFormat::R16:
		case TextureFormat::R16_SNORM:
		case TextureFormat::R16F:
		case TextureFormat::R32F:
		case TextureFormat::R8I:
		case TextureFormat::R8UI:
		case TextureFormat::R16I:
		case TextureFormat::R16UI:
		case TextureFormat::R32I:
		case TextureFormat::R32UI:
			return GL_RED;

		case TextureFormat::RG8:
		case TextureFormat::RG8_SNORM:
		case TextureFormat::RG16:
		case TextureFormat::RG16_SNORM:
		case TextureFormat::RG16F:
		case TextureFormat::RG32F:
		case TextureFormat::RG8I:
		case TextureFormat::RG8UI:
		case TextureFormat::RG16I:
		case TextureFormat::RG16UI:
		case TextureFormat::RG32I:
		case TextureFormat::RG32UI:
			return GL_RG;

		case TextureFormat::RGB8:
		case TextureFormat::RGB8_SNORM:
		case TextureFormat::RGB16_SNORM:
		case TextureFormat::SRGB8:
		case TextureFormat::RGB16F:
		case TextureFormat::RGB32F:
		case TextureFormat::R11F_G11F_B10F:
		case TextureFormat::RGB9_E5:
		case TextureFormat::RGB8I:
		case TextureFormat::RGB8UI:
		case TextureFormat::RGB16I:
		case TextureFormat::RGB16UI:
		case TextureFormat::RGB32I:
		case TextureFormat::RGB32UI:
			return GL_RGB;

		// The old formats only OpenGL has are given as RGBA8 (bytesPerPixel), as the other backends make them.
		case TextureFormat::R3_G3_B2:
		case TextureFormat::RGB4:
		case TextureFormat::RGB5:
		case TextureFormat::RGB10:
		case TextureFormat::RGB12:
		case TextureFormat::RGBA2:
		case TextureFormat::RGBA4:
		case TextureFormat::RGB5_A1:
		case TextureFormat::RGBA8:
		case TextureFormat::RGBA8_SNORM:
		case TextureFormat::RGB10_A2:
		case TextureFormat::SRGB8_ALPHA8:
		case TextureFormat::RGBA12:
		case TextureFormat::RGBA16:
		case TextureFormat::RGBA16F:
		case TextureFormat::RGBA32F:
		case TextureFormat::RGBA8I:
		case TextureFormat::RGBA8UI:
		case TextureFormat::RGBA16I:
		case TextureFormat::RGBA16UI:
		case TextureFormat::RGBA32I:
		case TextureFormat::RGBA32UI:
			return GL_RGBA;

		case TextureFormat::DEPTH_COMPONENT16:
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F:
			return GL_DEPTH_COMPONENT;

		case TextureFormat::DEPTH24_STENCIL8:
		case TextureFormat::DEPTH32F_STENCIL8:
			return GL_DEPTH_STENCIL;
		default:
			return GL_RGBA;
		}
	}

	static GLenum ToGLType(TextureFormat f)
	{
		switch (f) {

			// unsigned normalized
		case TextureFormat::R8:
		case TextureFormat::RG8:
		case TextureFormat::RGB8:
		case TextureFormat::RGBA8:
			return GL_UNSIGNED_BYTE;

			// signed normalized
		case TextureFormat::R8_SNORM:
		case TextureFormat::RG8_SNORM:
		case TextureFormat::RGB8_SNORM:
		case TextureFormat::RGBA8_SNORM:
			return GL_BYTE;

		case TextureFormat::R16:
		case TextureFormat::RG16:
		case TextureFormat::RGBA16:
			return GL_UNSIGNED_SHORT;

		case TextureFormat::R16_SNORM:
		case TextureFormat::RG16_SNORM:
		case TextureFormat::RGB16_SNORM:
			return GL_SHORT;

			// Given as RGBA8 (bytesPerPixel): the old formats only OpenGL has.
		case TextureFormat::R3_G3_B2:
		case TextureFormat::RGB4:
		case TextureFormat::RGB5:
		case TextureFormat::RGB10:
		case TextureFormat::RGB12:
		case TextureFormat::RGBA2:
		case TextureFormat::RGBA4:
		case TextureFormat::RGB5_A1:
		case TextureFormat::RGBA12:
			return GL_UNSIGNED_BYTE;

			// Packed, each texel one 32-bit word with red in its low bits, as Vulkan's and Direct3D's are given.
		case TextureFormat::RGB10_A2:
		case TextureFormat::RGB10_A2UI:
			return GL_UNSIGNED_INT_2_10_10_10_REV;
		case TextureFormat::R11F_G11F_B10F:
			return GL_UNSIGNED_INT_10F_11F_11F_REV;
		case TextureFormat::RGB9_E5:
			return GL_UNSIGNED_INT_5_9_9_9_REV;

			// float formats
		case TextureFormat::R16F:
		case TextureFormat::RG16F:
		case TextureFormat::RGB16F:
		case TextureFormat::RGBA16F:
			return GL_HALF_FLOAT;

		case TextureFormat::R32F:
		case TextureFormat::RG32F:
		case TextureFormat::RGB32F:
		case TextureFormat::RGBA32F:
			return GL_FLOAT;

			// integer formats
		case TextureFormat::R8I:
		case TextureFormat::RG8I:
		case TextureFormat::RGB8I:
		case TextureFormat::RGBA8I:
			return GL_BYTE;

		case TextureFormat::R8UI:
		case TextureFormat::RG8UI:
		case TextureFormat::RGB8UI:
		case TextureFormat::RGBA8UI:
			return GL_UNSIGNED_BYTE;

		case TextureFormat::R16I:
		case TextureFormat::RG16I:
		case TextureFormat::RGB16I:
		case TextureFormat::RGBA16I:
			return GL_SHORT;

		case TextureFormat::R16UI:
		case TextureFormat::RG16UI:
		case TextureFormat::RGB16UI:
		case TextureFormat::RGBA16UI:
			return GL_UNSIGNED_SHORT;

		case TextureFormat::R32I:
		case TextureFormat::RG32I:
		case TextureFormat::RGB32I:
		case TextureFormat::RGBA32I:
			return GL_INT;

		case TextureFormat::R32UI:
		case TextureFormat::RG32UI:
		case TextureFormat::RGB32UI:
		case TextureFormat::RGBA32UI:
			return GL_UNSIGNED_INT;

			// depth formats
		case TextureFormat::DEPTH_COMPONENT16: return GL_UNSIGNED_SHORT;
		case TextureFormat::DEPTH_COMPONENT24: return GL_FLOAT;
		case TextureFormat::DEPTH_COMPONENT32: return GL_FLOAT;
		case TextureFormat::DEPTH_COMPONENT32F: return GL_FLOAT;

		case TextureFormat::DEPTH24_STENCIL8:
			return GL_UNSIGNED_INT_24_8;

		case TextureFormat::DEPTH32F_STENCIL8:
			return GL_FLOAT_32_UNSIGNED_INT_24_8_REV;
		default:
			return GL_UNSIGNED_BYTE;
		}
	}

	static GLenum ToOpenglTargetType(TextureDimension dimension)
	{
		switch (dimension) {
		case TextureDimension::Tex2D: return GL_TEXTURE_2D;
		case TextureDimension::Tex3D: return GL_TEXTURE_3D;
		case TextureDimension::Array: return GL_TEXTURE_2D_ARRAY;
		case TextureDimension::Cube: return GL_TEXTURE_CUBE_MAP;
		default:;
		}

		return GL_TEXTURE_2D;
	}

	static GLenum toGLShaderStage(ShaderStage stage)
	{
		switch (stage)
		{
		case ShaderStage::Vertex:      return GL_VERTEX_SHADER;
		case ShaderStage::Fragment:    return GL_FRAGMENT_SHADER;
		case ShaderStage::Geometry:    return GL_GEOMETRY_SHADER;
		case ShaderStage::Compute:     return GL_COMPUTE_SHADER;
		case ShaderStage::TessControl: return GL_TESS_CONTROL_SHADER;
		case ShaderStage::TessEval:    return GL_TESS_EVALUATION_SHADER;
		default:
			return 0;
		}
	}

	static GLenum ToGLTopology(PrimitiveTopology t)
	{
		switch (t) {
		case PrimitiveTopology::Lines:    return GL_LINES;
		case PrimitiveTopology::LineStrip:   return GL_LINE_STRIP;
		case PrimitiveTopology::Points:   return GL_POINTS;
		case PrimitiveTopology::TriangleStrip:   return GL_TRIANGLE_STRIP;
		case PrimitiveTopology::Patches: return GL_PATCHES;
		case PrimitiveTopology::Triangles:
		default:                          return GL_TRIANGLES;
		}
	}

	static GLenum ToGLCullMode(CullMode c)
	{
		switch (c) {
		case CullMode::Front: return GL_FRONT;
		case CullMode::Back:  return GL_BACK;
		case CullMode::None:
		default:              return 0; // 0 = отключить cull
		}
	}

	static GLenum ToGLFrontFace(FrontFace f)
	{
		return (f == FrontFace::ClockWise) ? GL_CW : GL_CCW;
	}

	static GLenum ToGLFillMode(PolygonFillMode f)
	{
		return (f == PolygonFillMode::Line) ? GL_LINE : GL_FILL;
	}

	static GLenum ToGLBlendFactor(BlendFactor f)
	{
		switch (f) {
		case BlendFactor::Zero:             return GL_ZERO;
		case BlendFactor::One:              return GL_ONE;
		case BlendFactor::SrcAlpha:         return GL_SRC_ALPHA;
		case BlendFactor::OneMinusSrcAlpha: return GL_ONE_MINUS_SRC_ALPHA;
		default:                            return GL_ONE;
		}
	}

	// Если ещё нет маппера CompareOp -> GLenum:
	static GLint ToGLCompareFunc(CompareOp op)
	{
		switch (op) {
		case CompareOp::Less:         return GL_LESS;
		case CompareOp::LessEqual:    return GL_LEQUAL;
		case CompareOp::Greater:      return GL_GREATER;
		case CompareOp::GreaterEqual: return GL_GEQUAL;
		case CompareOp::Equal:        return GL_EQUAL;
		case CompareOp::NotEqual:     return GL_NOTEQUAL;
		case CompareOp::Always:       return GL_ALWAYS;
		case CompareOp::Never:        return GL_NEVER;
		case CompareOp::None:
		default:                      return GL_ALWAYS;
		}
	}

	static GLenum ToGLIndexType(IndexType t)
	{
		switch (t) {
		case IndexType::Uint16: return GL_UNSIGNED_SHORT;
		case IndexType::Uint32:
		default:                return GL_UNSIGNED_INT;
		}
	}

	GLenum OpenGLRHI::toGLBufferTarget(BufferUsage usage) const
	{
		// Only where the buffer is created and mapped; every draw and descriptor bind names its own target,
		// so a multi-usage buffer serves all its roles whichever one is picked here.
		if (usage & BufferUsage::Vertex)   return GL_ARRAY_BUFFER;
		if (usage & BufferUsage::Index)    return GL_ELEMENT_ARRAY_BUFFER;
		if (usage & BufferUsage::Uniform)  return GL_UNIFORM_BUFFER;
		if (usage & BufferUsage::Storage)  return GL_SHADER_STORAGE_BUFFER;
		if (usage & BufferUsage::Indirect) return GL_DRAW_INDIRECT_BUFFER;
		return GL_ARRAY_BUFFER;
	}

	GLenum OpenGLRHI::toGLAccessFlags(CpuAccess access) const
	{
		// glBufferData's hint: who writes the buffer and who reads it (createBuffer). One the CPU reads back is not made
		// with a hint at all: it lives in the host's memory, mapped for good (makeBuffer).
		switch (access)
		{
		case CpuAccess::None:      return GL_STATIC_DRAW;
		case CpuAccess::Write:     return GL_DYNAMIC_DRAW;
		case CpuAccess::Read:      return GL_DYNAMIC_READ;
		case CpuAccess::ReadWrite: return GL_DYNAMIC_READ;
		default:                   return GL_DYNAMIC_DRAW;
		}
	}

	GLbitfield OpenGLRHI::toGLMapFlags(MapMode mode, CpuAccess access) const
	{
		GLbitfield flags = 0;

		// Доступ по направлению
		switch (mode)
		{
		case MapMode::Read:
			flags |= GL_MAP_READ_BIT;
			break;
		case MapMode::Write:
			flags |= GL_MAP_WRITE_BIT;
			break;
		case MapMode::ReadWrite:
			flags |= (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT);
			break;
		}

		// Invalidate/unsynchronized only for a write-only mapping, and never for one that reads.
		// This used to key off the buffer's CpuAccess alone, so mapping a ReadWrite buffer for reading
		// asked GL for GL_MAP_READ_BIT together with GL_MAP_INVALIDATE_RANGE_BIT -- an error, which
		// made glMapBufferRange return null and the read silently impossible.
		(void)access;
		if (mode == MapMode::Write)
		{
			flags |= GL_MAP_INVALIDATE_RANGE_BIT;
			flags |= GL_MAP_UNSYNCHRONIZED_BIT;
		}

		return flags;
	}

	bool isInteger(VertexFormat f)
	{
		switch (f) {
		case VertexFormat::Float:
		case VertexFormat::Float2:
		case VertexFormat::Float3:
		case VertexFormat::Float4:
			return false;
		case VertexFormat::Int:
		case VertexFormat::Int2:
		case VertexFormat::Int3:
		case VertexFormat::Int4:
		case VertexFormat::UInt:
		case VertexFormat::UInt2:
		case VertexFormat::UInt3:
		case VertexFormat::UInt4:
		case VertexFormat::Short4:
			return true;
		default:
			return false;
		}
	}


	GLenum OpenGLRHI::toGLType(VertexFormat f) const
	{
		switch (f) {
		case VertexFormat::Float:
		case VertexFormat::Float2:
		case VertexFormat::Float3:
		case VertexFormat::Float4:
			return GL_FLOAT;
		case VertexFormat::Int:
		case VertexFormat::Int2:
		case VertexFormat::Int3:
		case VertexFormat::Int4:
			return GL_INT;
		case VertexFormat::UInt:
		case VertexFormat::UInt2:
		case VertexFormat::UInt3:
		case VertexFormat::UInt4:
			return GL_UNSIGNED_INT;
		case VertexFormat::Short4Norm:
		case VertexFormat::Short4:
			return GL_SHORT;
		case VertexFormat::UShort4Norm:
			return GL_UNSIGNED_SHORT;
		default:
			return GL_FLOAT;
		}
	}

	GLint OpenGLRHI::toGLSize(VertexFormat f) const
	{
		switch (f)
		{
		case VertexFormat::Float:
		case VertexFormat::Int:
		case VertexFormat::UInt:

			return 1;
		case VertexFormat::Float2:
		case VertexFormat::Int2:
		case VertexFormat::UInt2:
			return 2;
		case VertexFormat::Float3:
		case VertexFormat::Int3:
		case VertexFormat::UInt3:
			return 3;
		case VertexFormat::Float4:
		case VertexFormat::Int4:
		case VertexFormat::UInt4:
		case VertexFormat::Short4Norm:
		case VertexFormat::UShort4Norm:
		case VertexFormat::Short4:
			return 4;
		default:
			return 3;
		}
	}


	GLCommandList* OpenGLRHI::recordingList(CommandListHandle cmd)
	{
		GLCommandList* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording) {
			return nullptr;
		}
		return list;
	}

	void OpenGLRHI::cmdEndRenderPass(CommandListHandle cmd)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdEndRenderPass{});
		}
	}

	void OpenGLRHI::invalidateAttachments(const bool atStart)
	{
		std::array<GLenum, 9> which{};
		GLsizei count = 0;
		for (uint32_t i = 0; i < m_passDesc.colorAttachmentCount && i < 8u; ++i) {
			const auto& att = m_passDesc.colorAttachments[i];
			// Never an integer one: NVIDIA's GL takes its invalidation for a draw into it without a fragment shader, as
			// its validation says each time, and an invalidation is only a hint -- kept, it is what a don't-care may be.
			if (integerFormat(att.format).channels != 0) {
				continue;
			}
			if (atStart ? att.loadOp == AttachmentLoadOp::DontCare : att.storeOp == AttachmentStoreOp::DontCare) {
				which[count++] = static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i);
			}
		}
		if (m_passDesc.hasDepthStencil) {
			const auto& depth = m_passDesc.depthAttachment;
			if (atStart ? depth.loadOp == AttachmentLoadOp::DontCare : depth.storeOp == AttachmentStoreOp::DontCare) {
				which[count++] = depth.hasStencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
			}
		}
		if (count > 0 && m_passFramebuffer != 0) {
			// Over the pass's area alone, as Vulkan's ops: what lies outside it is kept.
			glInvalidateNamedFramebufferSubData(m_passFramebuffer, count, which.data(), m_passArea.x, m_passArea.y, m_passArea.width,
				m_passArea.height);
		}
	}

	void OpenGLRHI::execEndRenderPass()
	{
		if (m_passActive) {
			invalidateAttachments(false);
		}
		m_passActive = false;
		m_passFramebuffer = 0;
		g_glTarget = nullptr;
		glDisable(GL_SCISSOR_TEST);
		glBindFramebuffer(GL_FRAMEBUFFER, m_prevFramebuffer);
		m_prevFramebuffer = 0;
		m_currentPassHeight = 0;
	}

	void OpenGLRHI::cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			if (const auto* gp = getLive(m_pipelines, pipeline.id)) {
				pipelineBound(cmd, gp->label);
			}
			list->commands.emplace_back(CmdBindPipeline{ pipeline });
		}
	}

	void OpenGLRHI::execBindPipeline(PipelineHandle pipeline)
	{
		const GLGraphicsPipeline* gp = getLive(m_pipelines, pipeline.id);
		if (!gp || gp->programId == 0) {
			// Never the pipeline bound before it, at either point (cmdBindPipeline).
			RhiLog::error("OpenGLRHI: cmdBindPipeline: the pipeline is not live; what is drawn or dispatched after it is dropped");
			m_points[0].pipeline = {};
			m_points[1].pipeline = {};
			return;
		}
		// At its point, put on GL as a draw or a dispatch of that point runs (drawPipeline).
		const int point = gp->isCompute ? 1 : 0;
		m_points[point].pipeline = pipeline;
		m_lastPoint = point;
	}

	void OpenGLRHI::applyPipelineState(const GLGraphicsPipeline& gp)
	{
		glUseProgram(gp.programId);
		g_glPipeline = gp.label;

		if (gp.isCompute) {
			glBindVertexArray(0);
			return;
		}

		glBindVertexArray(gp.vaoId);

		// topology
		m_currentPrimitive = gp.primitiveGL;

		// polygon mode
		glPolygonMode(GL_FRONT_AND_BACK, gp.fillModeGL);

		if (gp.patchControlPoints > 0) {
			glPatchParameteri(GL_PATCH_VERTICES, static_cast<GLint>(gp.patchControlPoints));
			m_currentPrimitive = GL_PATCHES;
		}

		// cull
		if (gp.cullModeGL == 0) {
			glDisable(GL_CULL_FACE);
		}
		else {
			glEnable(GL_CULL_FACE);
			glCullFace(gp.cullModeGL);
		}
		glFrontFace(gp.frontFaceGL);
		// Pushed off by cmdSetDepthBias.
		if (gp.desc.depthBias) {
			glEnable(GL_POLYGON_OFFSET_FILL);
		}
		else {
			glDisable(GL_POLYGON_OFFSET_FILL);
		}

		// depth, by depthRule
		if (gp.depthTestEnabled) {
			glEnable(GL_DEPTH_TEST);
		}
		else {
			glDisable(GL_DEPTH_TEST);
		}
		glDepthFunc(gp.depthFuncGL);
		glDepthMask(gp.depthWriteEnabled ? GL_TRUE : GL_FALSE);

		// stencil
		if (const auto& stencil = gp.desc.depthStencilState.stencil; stencil.enabled) {
			auto op = [](const StencilOp o) -> GLenum { return o == StencilOp::Zero ? GL_ZERO : o == StencilOp::Replace ? GL_REPLACE : GL_KEEP; };
			glEnable(GL_STENCIL_TEST);
			glStencilFunc(ToGLCompareFunc(stencil.compareOp), stencil.reference, stencil.compareMask);
			glStencilOp(op(stencil.failOp), op(stencil.depthFailOp), op(stencil.passOp));
			glStencilMask(stencil.writeMask);
		}
		else {
			glDisable(GL_STENCIL_TEST);
		}

		// blend
		if (gp.blendEnabled) {
			glEnable(GL_BLEND);
			glBlendFuncSeparate(gp.blendSrcGL, gp.blendDstGL, gp.blendSrcAlphaGL, gp.blendDstAlphaGL);
		}
		else {
			glDisable(GL_BLEND);
		}

		// colour: none for a depth-only pipeline
		const GLboolean colorWrite = gp.desc.colorWrite ? GL_TRUE : GL_FALSE;
		glColorMask(colorWrite, colorWrite, colorWrite, colorWrite);
	}

	void OpenGLRHI::cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdBindVertexBuffer{ slot, handle, offset });
		}
	}

	void OpenGLRHI::execBindVertexBuffer(uint32_t slot, BufferHandle handle, uint32_t offset)
	{
		// The binding number, kept whatever pipeline is bound, put on its vertex array as a draw needs it.
		if (slot >= kMaxVertexBindings) {
			RhiLog::error("OpenGLRHI: cmdBindVertexBuffer: binding %u, at most %u", slot, kMaxVertexBindings - 1);
			return;
		}
		if (const auto* buf = getLive(m_buffers, handle.id)) {
			RhiLog::check(buf->desc.usage & BufferUsage::Vertex, "WRONG BUFFER TYPE BINDING");
		}
		m_vertexBinds[slot] = { handle, offset };
		m_vertexInputDirty = true;
	}

	void OpenGLRHI::cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdBindIndexBuffer{ handle, type, offset });
		}
	}

	void OpenGLRHI::execBindIndexBuffer(BufferHandle handle, IndexType type, uint32_t offset)
	{
		if (const auto* buf = getLive(m_buffers, handle.id)) {
			RhiLog::check(buf->desc.usage & BufferUsage::Index, "WRONG BUFFER TYPE BINDING");
		}
		m_indexBuffer = handle;
		m_currentIndexType = type;
		m_currentIndexOffset = offset;
		m_vertexInputDirty = true;
	}

	void OpenGLRHI::resetBound()
	{
		m_points = {};
		m_lastPoint = 0;
		m_unitsPipeline = {};
		m_appliedPipeline = {};
		glUseProgram(0);
		m_vertexBinds = {};
		m_indexBuffer = {};
		m_currentIndexOffset = 0;
		m_vertexInputDirty = true;
		m_vertexInputVao = 0;
		m_passActive = false;
		m_passFramebuffer = 0;
	}

	const GLGraphicsPipeline* OpenGLRHI::drawPipeline(const char* command, const bool compute)
	{
		const int pointIndex = compute ? 1 : 0;
		auto& point = m_points[pointIndex];
		const GLGraphicsPipeline* gp = getLive(m_pipelines, point.pipeline.id);
		if (!gp || gp->programId == 0) {
			RhiLog::error("OpenGLRHI: %s with no live %s pipeline bound, dropped", command, compute ? "compute" : "graphics");
			return nullptr;
		}
		if (!compute && !m_passActive) {
			RhiLog::error("OpenGLRHI: %s outside a render pass, dropped", command);
			return nullptr;
		}
		if (m_appliedPipeline.id != point.pipeline.id) {
			applyPipelineState(*gp);
			m_appliedPipeline = point.pipeline;
		}
		// The units hold sets put there by another pipeline's layout (the other point's, or this one's before): all of
		// this one's go on again, each read by its layout. Only the sets it has: one past them waits for a pipeline that
		// has it.
		if (m_unitsPipeline.id != point.pipeline.id) {
			point.dirtySets = (1u << kGLMaxSets) - 1u;
			m_unitsPipeline = point.pipeline;
		}
		const auto sets = static_cast<uint32_t>((std::min)(gp->setLayouts.size(), static_cast<size_t>(kGLMaxSets)));
		for (uint32_t number = 0; number < sets; ++number) {
			if (point.dirtySets & (1u << number)) {
				point.dirtySets &= ~(1u << number);
				if (point.sets[number].bindings) {
					applySet(point.sets[number], *gp);
				}
			}
		}
		if (compute) {
			return gp;
		}
		if (m_vertexInputDirty || m_vertexInputVao != gp->vaoId) {
			// Each binding its layout has, by its number, with its stride: none where nothing is bound there.
			for (const VertexBindingDesc& b : gp->desc.layout.bindings) {
				const VertexBind* bound = b.binding < kMaxVertexBindings ? &m_vertexBinds[b.binding] : nullptr;
				const GLBuffer* buf = bound ? getLive(m_buffers, bound->buffer.id) : nullptr;
				glVertexArrayVertexBuffer(gp->vaoId, b.binding, buf ? buf->id : 0, buf ? static_cast<GLintptr>(bound->offset) : 0,
					static_cast<GLsizei>(b.stride));
			}
			const GLBuffer* index = getLive(m_buffers, m_indexBuffer.id);
			glVertexArrayElementBuffer(gp->vaoId, index ? index->id : 0);
			m_vertexInputDirty = false;
			m_vertexInputVao = gp->vaoId;
		}
		return gp;
	}

	bool OpenGLRHI::indexedIndirectAllowed(const char* command) const
	{
		if (m_currentIndexOffset == 0) {
			return true;
		}
		RhiLog::error("OpenGLRHI: %s with the index buffer bound at offset %u, dropped: an indexed indirect draw takes indices from "
			"the buffer's start on every backend (cmdBindIndexBuffer)", command, m_currentIndexOffset);
		return false;
	}

	void OpenGLRHI::cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDraw{ vertexCount, instanceCount, firstVertex, firstInstance });
		}
	}

	void OpenGLRHI::execDraw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
	{
		if (!drawPipeline("cmdDraw", false)) {
			return;
		}
		if (vertexCount == 0 || instanceCount == 0) {
			return;
		}

		if (instanceCount == 1 && firstInstance == 0) {
			glDrawArrays(m_currentPrimitive,
				static_cast<GLint>(firstVertex),
				static_cast<GLsizei>(vertexCount));
		}
		else if (firstInstance == 0) {
			glDrawArraysInstanced(m_currentPrimitive,
				static_cast<GLint>(firstVertex),
				static_cast<GLsizei>(vertexCount),
				static_cast<GLsizei>(instanceCount));
		}
		else {
			// Base instance shifts where per-instance attributes are fetched from, which is what
			// Vulkan's firstInstance does. glDrawArraysInstanced has no such argument, so taking
			// this branch off the plain instanced call is the difference between honouring the
			// parameter and silently ignoring it.
			glDrawArraysInstancedBaseInstance(m_currentPrimitive,
				static_cast<GLint>(firstVertex),
				static_cast<GLsizei>(vertexCount),
				static_cast<GLsizei>(instanceCount),
				static_cast<GLuint>(firstInstance));
		}
	}

	void OpenGLRHI::cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDrawIndexed{ indexCount, instanceCount, firstIndex, vertexOffset, firstInstance });
		}
	}

	void OpenGLRHI::cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDrawIndirect{ buffer, offset, drawCount, stride });
		}
	}

	void OpenGLRHI::cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDrawIndexedIndirect{ buffer, offset, drawCount, stride });
		}
	}

	void OpenGLRHI::execDrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
	{
		if (!drawPipeline("cmdDrawIndexed", false)) {
			return;
		}
		if (indexCount == 0 || instanceCount == 0) {
			return;
		}

		const GLenum glIndexType = ToGLIndexType(m_currentIndexType);
		const GLsizei indexSize = (m_currentIndexType == IndexType::Uint16) ? sizeof(uint16_t) : sizeof(uint32_t);

		uintptr_t baseOffsetBytes = static_cast<uintptr_t>(m_currentIndexOffset);
		uintptr_t firstIndexBytes = static_cast<uintptr_t>(firstIndex) * indexSize;
		const void* indexOffset = reinterpret_cast<const void*>(baseOffsetBytes + firstIndexBytes);

		if (firstInstance != 0) {
			// Covers a non-zero vertexOffset too: base vertex is an argument here, so there is no
			// need for a fourth branch. See execDraw for why the base-instance call is not optional.
			glDrawElementsInstancedBaseVertexBaseInstance(
				m_currentPrimitive,
				static_cast<GLsizei>(indexCount),
				glIndexType,
				indexOffset,
				static_cast<GLsizei>(instanceCount),
				vertexOffset,
				static_cast<GLuint>(firstInstance)
			);
		}
		else if (vertexOffset == 0) {
			glDrawElementsInstanced(
				m_currentPrimitive,
				static_cast<GLsizei>(indexCount),
				glIndexType,
				indexOffset,
				static_cast<GLsizei>(instanceCount)
			);
		}
		else {
			glDrawElementsInstancedBaseVertex(
				m_currentPrimitive,
				static_cast<GLsizei>(indexCount),
				glIndexType,
				indexOffset,
				static_cast<GLsizei>(instanceCount),
				vertexOffset
			);
		}
	}

	void OpenGLRHI::execDrawIndirect(BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride)
	{
		if (!drawPipeline("cmdDrawIndirect", false)) {
			return;
		}
		const GLBuffer* buf = getLive(m_buffers, buffer.id);
		if (!buf || drawCount == 0) {
			return;
		}
		glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buf->id);
		if (drawCount == 1) {
			glDrawArraysIndirect(m_currentPrimitive, reinterpret_cast<const void*>(offset));
		}
		else {
			glMultiDrawArraysIndirect(m_currentPrimitive, reinterpret_cast<const void*>(offset),
				static_cast<GLsizei>(drawCount), static_cast<GLsizei>(stride ? stride : 16u));
		}
	}

	void OpenGLRHI::execDrawIndexedIndirect(BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride)
	{
		if (!drawPipeline("cmdDrawIndexedIndirect", false) || !indexedIndirectAllowed("cmdDrawIndexedIndirect")) {
			return;
		}
		const GLBuffer* buf = getLive(m_buffers, buffer.id);
		if (!buf || drawCount == 0) {
			return;
		}
		glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buf->id);
		if (drawCount == 1) {
			glDrawElementsIndirect(m_currentPrimitive, ToGLIndexType(m_currentIndexType),
				reinterpret_cast<const void*>(offset));
		}
		else {
			glMultiDrawElementsIndirect(m_currentPrimitive, ToGLIndexType(m_currentIndexType),
				reinterpret_cast<const void*>(offset), static_cast<GLsizei>(drawCount),
				static_cast<GLsizei>(stride ? stride : 20u));
		}
	}

	void OpenGLRHI::cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDrawIndexedIndirectCount{ buffer, offset, countBuffer, countOffset, maxDrawCount, stride });
		}
	}

	void OpenGLRHI::execDrawIndexedIndirectCount(BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride)
	{
		if (!drawPipeline("cmdDrawIndexedIndirectCount", false) || !indexedIndirectAllowed("cmdDrawIndexedIndirectCount")) {
			return;
		}
		const GLBuffer* buf = getLive(m_buffers, buffer.id);
		const GLBuffer* countBuf = getLive(m_buffers, countBuffer.id);
		if (!buf || !countBuf || maxDrawCount == 0) {
			return;
		}
		glBindBuffer(GL_DRAW_INDIRECT_BUFFER, buf->id);
		glBindBuffer(GL_PARAMETER_BUFFER, countBuf->id);
		glMultiDrawElementsIndirectCount(m_currentPrimitive, ToGLIndexType(m_currentIndexType),
			reinterpret_cast<const void*>(offset), static_cast<GLintptr>(countOffset),
			static_cast<GLsizei>(maxDrawCount), static_cast<GLsizei>(stride ? stride : 20u));
		glBindBuffer(GL_PARAMETER_BUFFER, 0);
	}

	void OpenGLRHI::cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDispatch{ groupCountX, groupCountY, groupCountZ });
		}
	}

	void OpenGLRHI::cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdDispatchIndirect{ buffer, offset });
		}
	}

	void OpenGLRHI::execDispatchIndirect(BufferHandle buffer, size_t offset)
	{
		if (!drawPipeline("cmdDispatchIndirect", true)) {
			return;
		}
		const GLBuffer* buf = getLive(m_buffers, buffer.id);
		if (!buf) {
			return;
		}
		glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, buf->id);
		glDispatchComputeIndirect(static_cast<GLintptr>(offset));
		glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
		if (m_storageImagesBound) {
			glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT
				| GL_TEXTURE_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT);
		}
	}

	void OpenGLRHI::execDispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
	{
		if (!drawPipeline("cmdDispatch", true)) {
			return;
		}
		if (groupCountX == 0 || groupCountY == 0 || groupCountZ == 0) {
			return;
		}
		glDispatchCompute(groupCountX, groupCountY, groupCountZ);
		// A texture it wrote is read after it as Vulkan's backend has it read (cmdDispatch): sampled, through an image, as
		// an attachment or by a copy, no barrier the caller's.
		if (m_storageImagesBound) {
			glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT
				| GL_TEXTURE_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT);
		}
	}

	RenderPassHandle OpenGLRHI::createRenderPass(const RenderPassDesc& desc)
	{
		// В OpenGL рендер-пасс — чисто описание: LoadOp/StoreOp/clear-значения.
		// Никаких GL-объектов создавать не нужно.
		GLRenderPass rp{};
		rp.desc = desc;
		rp.live = true;

		RenderPassHandle handle;
		handle.id = m_renderPasses.store(std::move(rp));
		return handle;
	}

	void OpenGLRHI::destroyRenderPass(RenderPassHandle renderPass)
	{
		onDevice([this, id = renderPass.id] { m_renderPasses.recycle(id); });
	}

	CommandListHandle OpenGLRHI::beginCommandList(CommandListType type)
	{
		drainAsked();
		if (m_openCommandList) {
			RhiLog::error("beginCommandList: the previous command list was never submitted");
		}
		GLCommandList list{};
		list.type = type;
		list.recording = true;
		list.live = true;
		list.commands.swap(m_spareCommands);
		list.pushData.swap(m_sparePushData);

		CommandListHandle handle;
		handle.id = m_commandLists.store(std::move(list));
		m_openCommandList = handle;
		return handle;
	}

	void OpenGLRHI::endCommandList(CommandListHandle cmd)
	{
		if (GLCommandList* list = getLive(m_commandLists, cmd.id)) {
			list->recording = false;
		}
	}

	void OpenGLRHI::executeCommand(const GLCommand& command)
	{
		std::visit([this](const auto& recorded) {
			using T = std::decay_t<decltype(recorded)>;
			if constexpr (std::is_same_v<T, CmdBeginRenderPass>) {
				execBeginRenderPass(recorded);
			}
			else if constexpr (std::is_same_v<T, CmdEndRenderPass>) {
				execEndRenderPass();
			}
			else if constexpr (std::is_same_v<T, CmdBindPipeline>) {
				execBindPipeline(recorded.pipeline);
			}
			else if constexpr (std::is_same_v<T, CmdBindVertexBuffer>) {
				execBindVertexBuffer(recorded.slot, recorded.handle, recorded.offset);
			}
			else if constexpr (std::is_same_v<T, CmdBindIndexBuffer>) {
				execBindIndexBuffer(recorded.handle, recorded.type, recorded.offset);
			}
			else if constexpr (std::is_same_v<T, CmdBindDescriptorSets>) {
				execBindDescriptorSets(recorded);
			}
			else if constexpr (std::is_same_v<T, CmdPushConstants>) {
				execPushConstants(m_replayingList->pushData.data() + recorded.offset, recorded.size);
			}
			else if constexpr (std::is_same_v<T, CmdDraw>) {
				execDraw(recorded.vertexCount, recorded.instanceCount, recorded.firstVertex, recorded.firstInstance);
			}
			else if constexpr (std::is_same_v<T, CmdDrawIndexed>) {
				execDrawIndexed(recorded.indexCount, recorded.instanceCount, recorded.firstIndex, recorded.vertexOffset, recorded.firstInstance);
			}
			else if constexpr (std::is_same_v<T, CmdDrawIndirect>) {
				execDrawIndirect(recorded.buffer, recorded.offset, recorded.drawCount, recorded.stride);
			}
			else if constexpr (std::is_same_v<T, CmdDrawIndexedIndirect>) {
				execDrawIndexedIndirect(recorded.buffer, recorded.offset, recorded.drawCount, recorded.stride);
			}
			else if constexpr (std::is_same_v<T, CmdDrawIndexedIndirectCount>) {
				execDrawIndexedIndirectCount(recorded.buffer, recorded.offset, recorded.countBuffer, recorded.countOffset, recorded.maxDrawCount, recorded.stride);
			}
			else if constexpr (std::is_same_v<T, CmdDispatch>) {
				execDispatch(recorded.groupCountX, recorded.groupCountY, recorded.groupCountZ);
			}
			else if constexpr (std::is_same_v<T, CmdDispatchIndirect>) {
				execDispatchIndirect(recorded.buffer, recorded.offset);
			}
			else if constexpr (std::is_same_v<T, CmdBlit>) {
				execBlit(recorded.src, recorded.dst, recorded.mask, recorded.filter);
			}
			else if constexpr (std::is_same_v<T, CmdSetScissor>) {
				execSetScissor(recorded.x, recorded.y, recorded.width, recorded.height);
			}
			else if constexpr (std::is_same_v<T, CmdSetDepthBias>) {
				execSetDepthBias(recorded.constant, recorded.slope, recorded.clamp);
			}
			else if constexpr (std::is_same_v<T, CmdPipelineBarrier>) {
				execPipelineBarrier(recorded.barrier);
			}
			else if constexpr (std::is_same_v<T, CmdGpuMark>) {
				auto& frame = mGpuFrames[mGpuFrameWrite];
				if (mGpuFrameOpen && frame.markCount < (recorded.endsPass ? kMaxGpuMarks : kGpuShaderMarks)) {
					glQueryCounter(frame.marks[frame.markCount], GL_TIMESTAMP);
					frame.labels[frame.markCount] = { recorded.label, recorded.endsPass };
					++frame.markCount;
				}
			}
			else if constexpr (std::is_same_v<T, CmdCopyBuffer>) {
				execCopyBuffer(recorded);
			}
			else if constexpr (std::is_same_v<T, CmdCopyTexture>) {
				execCopyTexture(recorded);
			}
		}, command);
	}

	void OpenGLRHI::submit(CommandListHandle handle)
	{
		SFE_GL_CONTEXT_HERE("submit");
		// What other threads asked, before the list is replayed: its buffers let go of wait for it (destroyBuffer).
		drainAsked();
		if (handle.id == m_openCommandList.id) {
			m_openCommandList = {};
		}
		GLCommandList* list = getLive(m_commandLists, handle.id);
		if (!list) {
			return;
		}

		if (mGpuFrames[0].start && !mGpuFrameOpen) {
			auto& frame = mGpuFrames[mGpuFrameWrite];
			glQueryCounter(frame.start, GL_TIMESTAMP);
			frame.markCount = 0;
			frame.issued = false;
			mGpuFrameOpen = true;
		}

		list->recording = false;
		uploadTransient();
		m_replayingList = list;
		m_storageImagesBound = false;
		// Each list starts with nothing bound, as on every backend.
		resetBound();
		for (const auto& command : list->commands) {
			executeCommand(command);
		}
		m_replayingList = nullptr;
		resetTransient();
		list->commands.clear();
		list->pushData.clear();
		m_spareCommands.swap(list->commands);
		m_sparePushData.swap(list->pushData);
		m_commandLists.recycle(handle.id);
		for (const auto id : std::exchange(m_pendingBufferDestroys, {})) {
			releaseBuffer({ id });
		}

		if (mGpuFrameOpen) {
			glQueryCounter(mGpuFrames[mGpuFrameWrite].end, GL_TIMESTAMP);
		}
		fenceUploads();
	}

	void OpenGLRHI::closeGpuFrame()
	{
		if (!mGpuFrames[0].start) {
			return;
		}
		if (mGpuFrameOpen) {
			mGpuFrames[mGpuFrameWrite].issued = true;
			mGpuFrameWrite = (mGpuFrameWrite + 1) % kGpuFrames;
			mGpuFrameOpen = false;
		}
		// Oldest first, from the slot written next: each frame the GPU is past is read, the latest of them the time; one not
		// finished ends the walk, as the ones after it are not either. Never waited for.
		for (int i = 0; i < kGpuFrames; ++i) {
			auto& frame = mGpuFrames[(mGpuFrameWrite + i) % kGpuFrames];
			if (!frame.issued) {
				continue;
			}
			GLuint available = 0;
			glGetQueryObjectuiv(frame.end, GL_QUERY_RESULT_AVAILABLE, &available);
			if (!available) {
				break;
			}
			frame.issued = false;
			GLuint64 start = 0;
			GLuint64 end = 0;
			glGetQueryObjectui64v(frame.start, GL_QUERY_RESULT, &start);
			glGetQueryObjectui64v(frame.end, GL_QUERY_RESULT, &end);
			if (end > start) {
				mLastGpuMs = static_cast<double>(end - start) / 1'000'000.0;
			}
			// Its marks are before its end on the GPU, so done with it.
			if (frame.markCount > 1) {
				GLuint64 first = 0;
				double atMs[kMaxGpuMarks]{};
				for (uint32_t mark = 0; mark < frame.markCount; ++mark) {
					GLuint64 ns = 0;
					glGetQueryObjectui64v(frame.marks[mark], GL_QUERY_RESULT, &ns);
					first = mark == 0 ? ns : first;
					atMs[mark] = static_cast<double>(ns - first) / 1'000'000.0;
				}
				publishGpuSpans(frame.labels, atMs, frame.markCount);
			}
		}
	}

	void OpenGLRHI::beginFrame()
	{
		drainAsked();
		waitFrameSlot();
		fenceUploads();
	}

	void OpenGLRHI::waitFrameSlot()
	{
		auto& fence = mFrameFences[mFrameSlot];
		if (fence) {
			glClientWaitSync(static_cast<GLsync>(fence), GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_MAX);
			glDeleteSync(static_cast<GLsync>(fence));
			fence = nullptr;
		}
	}

	void OpenGLRHI::drainAsked()
	{
		m_mailbox.drain();
		if (m_uploadsGiven) {
			fenceUploads();
		}
	}

	void OpenGLRHI::onDevice(std::function<void()> call)
	{
		if (onDeviceThread()) {
			drainAsked();
			call();
			return;
		}
		m_mailbox.post(std::move(call));
	}

	UploadArena::Slice OpenGLRHI::stage(const void* bytes, const size_t size, const char* what)
	{
		if (!m_uploads || !bytes || size == 0) {
			return {};
		}
		// 16: a texel offset into the unpack buffer is a multiple of its type's size, a buffer copy's of nothing.
		auto slice = m_uploads->take(size, 16);
		if (!slice) {
			RhiLog::error("OpenGLRHI::%s: no upload memory for %zu bytes; nothing written", what, size);
			return {};
		}
		std::memcpy(slice.data, bytes, size);
		return slice;
	}

	void OpenGLRHI::giveBack(const UploadArena::Slice& slice)
	{
		if (slice && m_uploads) {
			m_uploads->giveBack(slice, m_uploadMarks + 1);
			m_uploadsGiven = true;
		}
	}

	void OpenGLRHI::fenceUploads()
	{
		if (!m_uploads) {
			return;
		}
		if (m_uploadsGiven) {
			++m_uploadMarks;
			m_uploadFences.push_back({ m_uploadMarks, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) });
			m_uploadsGiven = false;
		}
		uint64_t done = 0;
		size_t passed = 0;
		for (; passed < m_uploadFences.size(); ++passed) {
			const auto sync = static_cast<GLsync>(m_uploadFences[passed].sync);
			// Flushed, or a fence the driver still holds is never passed where nothing else flushes (the load).
			const GLenum state = glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
			if (state != GL_ALREADY_SIGNALED && state != GL_CONDITION_SATISFIED) {
				break;
			}
			done = m_uploadFences[passed].mark;
			glDeleteSync(sync);
		}
		if (passed == 0) {
			return;
		}
		m_uploadFences.erase(m_uploadFences.begin(), m_uploadFences.begin() + static_cast<std::ptrdiff_t>(passed));
		m_uploads->collect(done);
	}

	void OpenGLRHI::setPresentBlitSource(TextureHandle texture, SamplerHandle)
	{
		m_presentBlitTexture = texture;
	}

	void OpenGLRHI::setPixelCost(const BufferHandle buffer, const std::vector<PixelCostRegion>& regions)
	{
		m_pixelCostBuffer = buffer;
		m_pixelCostRegions = regions;
	}

	bool OpenGLRHI::readTexture(TextureHandle handle, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer)
	{
		SFE_GL_CONTEXT_HERE("readTexture");
		drainAsked();
		const GLTexture* tex = getLive(textures, handle.id);
		if (!tex) {
			return false;
		}
		// `layer`: the slice of an array, a volume or a cube; a plain 2D texture has the one.
		const bool isArray = tex->desc.dimension == TextureDimension::Array || tex->desc.dimension == TextureDimension::Tex3D;
		const bool isCube = tex->desc.dimension == TextureDimension::Cube;
		if (tex->desc.sampleCount > 1 || isBlockCompressed(tex->desc.format) || (isCube && layer >= 6u)) {
			return false;
		}
		if (isArray) {
			// As many as createTexture made.
			if (layer >= (std::max)(1u, tex->desc.depth)) {
				return false;
			}
		}
		width = static_cast<int>(tex->desc.width);
		height = static_cast<int>(tex->desc.height);
		if (width <= 0 || height <= 0) {
			return false;
		}

		// Read from the texture itself, not through a framebuffer, which takes only the formats GL can draw into (no
		// signed, no shared exponent): the slice `layer` names -- an array's layer, a volume's depth, a cube's face (GL's
		// face order, +X -X +Y -Y +Z -Z, the one every backend keeps) -- its texels raw, as they are given (ToGLFormat,
		// ToGLType: bytesPerPixel's layout), row 0 first; then by the one rule (texelToRgba8). Depth as floats,
		// whatever it is kept as. What a shader stored into it is waited for first.
		glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		const auto format = tex->desc.format;
		const bool isDepth = format == TextureFormat::DEPTH_COMPONENT16 || format == TextureFormat::DEPTH_COMPONENT24
			|| format == TextureFormat::DEPTH_COMPONENT32 || format == TextureFormat::DEPTH_COMPONENT32F
			|| format == TextureFormat::DEPTH24_STENCIL8 || format == TextureFormat::DEPTH32F_STENCIL8;
		const GLint z = isArray || isCube ? static_cast<GLint>(layer) : 0;
		const size_t texels = static_cast<size_t>(width) * static_cast<size_t>(height);
		rgba.resize(texels * 4u);
		if (isDepth) {
			std::vector<float> depth(texels);
			glGetTextureSubImage(tex->id, 0, 0, 0, z, width, height, 1, GL_DEPTH_COMPONENT, GL_FLOAT,
				static_cast<GLsizei>(depth.size() * sizeof(float)), depth.data());
			for (size_t i = 0; i < texels; ++i) {
				depthToRgba8(depth[i], rgba.data() + i * 4u);
			}
			return true;
		}
		const size_t texelBytes = bytesPerPixel(format);
		std::vector<uint8_t> raw(texels * texelBytes);
		glGetTextureSubImage(tex->id, 0, 0, 0, z, width, height, 1, ToGLFormat(format), ToGLType(format),
			static_cast<GLsizei>(raw.size()), raw.data());
		for (size_t i = 0; i < texels; ++i) {
			texelToRgba8(format, raw.data() + i * texelBytes, rgba.data() + i * 4u);
		}
		return true;
	}

	void OpenGLRHI::present()
	{
		SFE_GL_CONTEXT_HERE("present");
		closeGpuFrame();
		fenceUploads();
		const RhiSurface surface = hostSurface();
		if (!surface.window) {
			return;
		}
		if (hostPresentsToScreen() && surface.visible && m_presentBlitTexture) {
			glDisable(GL_SCISSOR_TEST);
			const GLTexture* tex = getLive(textures, m_presentBlitTexture.id);
			if (tex) {
				if (m_presentReadGlFbo == 0) {
					glGenFramebuffers(1, &m_presentReadGlFbo);
				}
				if (m_presentReadGlFbo != 0 && m_presentReadTexId != m_presentBlitTexture.id) {
					glBindFramebuffer(GL_READ_FRAMEBUFFER, m_presentReadGlFbo);
					glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex->id, 0);
					m_presentReadTexId = m_presentBlitTexture.id;
				}
				const int dstW = surface.backbufferWidth > 0 ? surface.backbufferWidth : surface.renderWidth;
				const int dstH = surface.backbufferHeight > 0 ? surface.backbufferHeight : surface.renderHeight;
				const int srcW = static_cast<int>(tex->desc.width);
				const int srcH = static_cast<int>(tex->desc.height);
				if (srcW > 0 && srcH > 0 && dstW > 0 && dstH > 0 && m_presentReadGlFbo != 0) {
					glBindFramebuffer(GL_READ_FRAMEBUFFER, m_presentReadGlFbo);
					glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
					glBlitFramebuffer(0, 0, srcW, srcH, 0, 0, dstW, dstH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
					glBindFramebuffer(GL_FRAMEBUFFER, 0);
				}
			}
		}
		glFlush();
		if (hostPresentsToScreen() && surface.visible) {
			glfwSwapBuffers(surface.window);
		}
		// The frame's fence, its slot then the next: waited for as that slot's frame begins. A hidden window, which nothing
		// swaps, ran on ahead of the GPU by as many frames as the driver would queue before (a frame's time said little of
		// what it cost, and the GPU's timings never came back); a slot's frame begun is now as far ahead as any backend.
		waitFrameSlot();
		mFrameFences[mFrameSlot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		mFrameSlot = (mFrameSlot + 1) % kFramesInFlight;
	}

	void OpenGLRHI::cmdBeginRenderPass(CommandListHandle cmd, const RenderPassBeginInfo& beginInfo)
	{
		GLCommandList* list = recordingList(cmd);
		if (!list) {
			return;
		}

		CmdBeginRenderPass rec;
		rec.info = beginInfo;
		rec.info.overrideClearColors = {};
		rec.info.overrideClearDepth = nullptr;
		rec.info.overrideClearStencil = nullptr;
		rec.overrideColorCount = static_cast<uint8_t>((std::min)(beginInfo.overrideClearColors.size(), std::size(rec.clearColors)));
		std::copy_n(beginInfo.overrideClearColors.begin(), rec.overrideColorCount, rec.clearColors);
		if (beginInfo.overrideClearDepth) {
			rec.hasOverrideDepth = true;
			rec.clearDepth = *beginInfo.overrideClearDepth;
		}
		if (beginInfo.overrideClearStencil) {
			rec.hasOverrideStencil = true;
			rec.clearStencil = *beginInfo.overrideClearStencil;
		}
		list->commands.emplace_back(std::move(rec));
	}

	void OpenGLRHI::execBeginRenderPass(const CmdBeginRenderPass& recorded)
	{
		RenderPassBeginInfo beginInfo = recorded.info;
		beginInfo.overrideClearColors = std::span<const RhiVec4>(recorded.clearColors, recorded.overrideColorCount);
		m_passActive = false;
		m_passFramebuffer = 0;
		if (recorded.hasOverrideDepth) {
			beginInfo.overrideClearDepth = &recorded.clearDepth;
		}
		if (recorded.hasOverrideStencil) {
			beginInfo.overrideClearStencil = &recorded.clearStencil;
		}

		const GLRenderPass* rpPtr = getLive(m_renderPasses, beginInfo.renderPass.id);
		const GLFramebuffer* passFb = getLive(framebuffers, beginInfo.framebuffer.id);
		if (!rpPtr || !passFb) {
			// The window is never a render pass's target (cmdBlit): no framebuffer is refused as a dead one is.
			RhiLog::error("OpenGLRHI: cmdBeginRenderPass rejected: %s", !rpPtr ? "the render pass is not live"
				: beginInfo.framebuffer ? "the framebuffer is not live" : "no framebuffer");
			return;
		}

		const GLRenderPass& rp = *rpPtr;
		g_glTarget = nullptr;
		for (const auto& att : passFb->desc.colorAttachments) {
			if (const auto* t = getLive(textures, att.texture.id); t && t->desc.debugName) {
				g_glTarget = t->desc.debugName;
				break;
			}
		}
		if (!g_glTarget && passFb->desc.depthStencilAttachment) {
			if (const auto* t = getLive(textures, passFb->desc.depthStencilAttachment->texture.id)) {
				g_glTarget = t->desc.debugName;
			}
		}

		// Сохраняем предыдущий FBO, чтобы вернуть в endRenderPass
		GLint prevFbo = 0;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
		m_prevFramebuffer = static_cast<GLuint>(prevFbo);
		// The area every backend gives the pass (passViewport, passArea): a width or height of 0 reaches the framebuffer's
		// edge; the clears cover, and the draws are cut to, what of it lies inside the framebuffer.
		RhiRect view;
		RhiRect area;
		glBindFramebuffer(GL_FRAMEBUFFER, passFb->id);
		view = passViewport(beginInfo, passFb->desc.width, passFb->desc.height);
		area = passArea(beginInfo, passFb->desc.width, passFb->desc.height);
		m_passActive = true;
		m_passFramebuffer = passFb->id;
		m_passDesc = rp.desc;
		m_passArea = area;
		invalidateAttachments(true);
		const int w = view.width;
		const int h = view.height;


		// Every pass's timed fragment shaders add to the pixel cost view's region of its size (setPixelCost); a pass of no
		// region's size (a shadow map) to the 0 x 0 one. Bound again each pass, as what a pass binds is the context's.
		if (const auto* cost = getLive(m_buffers, m_pixelCostBuffer.id)) {
			const PixelCostRegion* chosen = nullptr;
			for (const auto& region : m_pixelCostRegions) {
				// A half size rounded up is a texel wider than the region, rounded down: its last column is dropped.
				const bool fits = region.width > 0 && std::abs(w - static_cast<int>(region.width)) <= 1
					&& std::abs(h - static_cast<int>(region.height)) <= 1;
				if (fits || (!chosen && region.width == 0)) {
					chosen = &region;
				}
				if (fits) {
					break;
				}
			}
			if (chosen) {
				glBindBufferRange(GL_SHADER_STORAGE_BUFFER, kPixelCostBinding, cost->id, static_cast<GLintptr>(chosen->offset),
					static_cast<GLsizeiptr>(chosen->size));
			}
		}

		glViewport(view.x, view.y, w, h);
		glDepthRange(0.f, 1.f);
		// Clip depth 0..1 as it is where the pass says so (RenderPassDepthAttachmentDesc::clipZeroToOne), as Vulkan's pipelines.
		const bool clipZeroToOne = rp.desc.hasDepthStencil && rp.desc.depthAttachment.clipZeroToOne;
		glClipControl(GL_LOWER_LEFT, clipZeroToOne ? GL_ZERO_TO_ONE : GL_NEGATIVE_ONE_TO_ONE);
		m_currentPassHeight = h;
		glEnable(GL_SCISSOR_TEST);
		glScissor(area.x, area.y, area.width, area.height);
		// The clears obey the colour mask, which a depth-only pipeline (GraphicsPipelineDesc::colorWrite) leaves off.
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		// What is drawn into a target that keeps its colour in sRGB is put into it so, as the other backends do; off for the
		// rest, the window's own among them.
		const auto keptInSrgb = [](const RenderPassColorAttachmentDesc& att) {
			return att.format == TextureFormat::SRGB8_ALPHA8 || att.format == TextureFormat::SRGB8;
		};
		if (std::any_of(rp.desc.colorAttachments, rp.desc.colorAttachments + rp.desc.colorAttachmentCount, keptInSrgb)) {
			glEnable(GL_FRAMEBUFFER_SRGB);
		}
		else {
			glDisable(GL_FRAMEBUFFER_SRGB);
		}

		// --- Clear color attachments (если loadOp == Clear) ---
		for (uint32_t i = 0; i < rp.desc.colorAttachmentCount; ++i)
		{
			const auto& att = rp.desc.colorAttachments[i];
			if (att.loadOp != AttachmentLoadOp::Clear)
				continue;

			const RhiVec4 color = i < beginInfo.overrideClearColors.size() ? beginInfo.overrideClearColors[i] : att.clearColor;

			// An integer attachment is cleared by whole numbers (GL leaves a float clear of one undefined), the colour's
			// values as Direct3D clears an integer view.
			const IntegerFormat integer = integerFormat(att.format);
			const float c[4] = { color.x, color.y, color.z, color.w };
			if (integer.channels == 0) {
				glClearBufferfv(GL_COLOR, static_cast<GLint>(i), c);
			}
			else if (integer.isSigned) {
				const GLint v[4] = { static_cast<GLint>(c[0]), static_cast<GLint>(c[1]), static_cast<GLint>(c[2]), static_cast<GLint>(c[3]) };
				glClearBufferiv(GL_COLOR, static_cast<GLint>(i), v);
			}
			else {
				GLuint v[4];
				for (int k = 0; k < 4; ++k) {
					v[k] = static_cast<GLuint>((std::max)(c[k], 0.f));
				}
				glClearBufferuiv(GL_COLOR, static_cast<GLint>(i), v);
			}
		}

		// --- Clear depth/stencil (если есть и loadOp == Clear) ---
		if (rp.desc.hasDepthStencil && rp.desc.depthAttachment.loadOp == AttachmentLoadOp::Clear)
		{
			float depth = rp.desc.depthAttachment.clearDepth;
			uint8_t stencil = rp.desc.depthAttachment.clearStencil;

			if (beginInfo.overrideClearDepth) {
				depth = *beginInfo.overrideClearDepth;
			}
			if (rp.desc.depthAttachment.hasStencil && beginInfo.overrideClearStencil) {
				stencil = *beginInfo.overrideClearStencil;
			}

			// На время clear depth буфера логично обеспечить включённую запись по глубине
			GLboolean oldDepthMask;
			glGetBooleanv(GL_DEPTH_WRITEMASK, &oldDepthMask);
			glDepthMask(GL_TRUE);

			if (rp.desc.depthAttachment.hasStencil) {
				// The clear writes the stencil's bits the mask lets through: all of them.
				glStencilMask(0xFF);
				glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, static_cast<GLint>(stencil));
			}
			else {
				glClearBufferfv(GL_DEPTH, 0, &depth);
			}

			glDepthMask(oldDepthMask);
		}
		// The clears moved the masks: the bound pipeline's state goes on again at the next draw (drawPipeline).
		m_appliedPipeline = {};
	}

	void OpenGLRHI::cmdPushConstants(CommandListHandle cmd, PipelineHandle, ShaderStage, const void* data, uint32_t size)
	{
		GLCommandList* list = recordingList(cmd);
		if (!list || !data || size == 0) {
			return;
		}

		CmdPushConstants rec{ static_cast<uint32_t>(list->pushData.size()), size };
		list->pushData.insert(list->pushData.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
		list->commands.emplace_back(rec);
	}

	void OpenGLRHI::execPushConstants(const void* data, uint32_t size)
	{
		if (!data || size == 0) {
			return;
		}

		// emulation push constant in GL via UBO
		if (!m_pushConstantUBO) {
			glCreateBuffers(1, &m_pushConstantUBO);
			glNamedBufferData(m_pushConstantUBO, 256, nullptr, GL_DYNAMIC_DRAW);
			// Zeros past what a pipeline pushes, as createBuffer's buffers start.
			glClearNamedBufferData(m_pushConstantUBO, GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE, nullptr);
		}

		glNamedBufferSubData(m_pushConstantUBO, 0, size, data);
		glBindBufferBase(GL_UNIFORM_BUFFER, m_pushConstantPos, m_pushConstantUBO);
	}

	DescriptorSetLayoutHandle OpenGLRHI::createDescriptorSetLayout(
		const DescriptorSetLayoutDesc& desc)
	{
		// Same rule as the Vulkan side: one binding number, one descriptor. OpenGL could tolerate a
		// repeat, since an image and a buffer land in separate namespaces here, but a layout that only
		// works on one backend is worse than one that is refused on both.
		if (descriptorLayoutHasDuplicateBinding(desc)) {
			RhiLog::error(
				"createDescriptorSetLayout: a binding number is declared twice; one binding, one descriptor");
			return {};
		}

		GLDescriptorSetLayout layout{};
		layout.desc = desc;
		layout.live = true;

		DescriptorSetLayoutHandle h;
		h.id = m_descriptorSetLayouts.store(std::move(layout));
		return h;
	}


	void OpenGLRHI::destroyDescriptorSetLayout(DescriptorSetLayoutHandle layout)
	{
		onDevice([this, id = layout.id] { m_descriptorSetLayouts.recycle(id); });
	}

	DescriptorSetHandle OpenGLRHI::allocateDescriptorSet(DescriptorSetLayoutHandle layout)
	{
		const GLDescriptorSetLayout* layoutObj = getLive(m_descriptorSetLayouts, layout.id);
		if (!layoutObj)
			return {};

		GLDescriptorSet set{};
		set.layout = layoutObj->desc;
		set.live = true;
		set.bindings->reserve(set.layout.bindings.size());
		for (const auto& b : set.layout.bindings) {
			GLDescriptorBindingData data;
			data.binding = b.binding;
			data.type = b.type;
			set.bindings->push_back(std::move(data));
		}

		DescriptorSetHandle h;
		h.id = m_descriptorSets.store(std::move(set));
		return h;
	}


	void OpenGLRHI::freeDescriptorSet(DescriptorSetHandle set)
	{
		onDevice([this, id = set.id] { m_descriptorSets.recycle(id); });
	}

	void OpenGLRHI::updateDescriptorSets(const std::vector<WriteDescriptor>& writes)
	{
		// A set's contents are read as the device's thread records a bind: written there, as every write off it is.
		if (onDeviceThread()) {
			drainAsked();
			writeDescriptors(writes);
			return;
		}
		m_mailbox.post([this, writes] { writeDescriptors(writes); });
	}

	void OpenGLRHI::writeDescriptors(const std::vector<WriteDescriptor>& writes)
	{
		for (const auto& w : writes)
		{
			GLDescriptorSet* set = getLive(m_descriptorSets, w.set.id);
			if (!set)
				continue;

			// The layout fixes the descriptor type at every binding, so the layout decides what is
			// written here, not the caller's WriteDescriptor::type. Matching a slot on binding *and*
			// type used to append a second slot when the two disagreed, which left the original slot
			// authoritative and made the rewrite silently invisible -- while Vulkan handed the same
			// input to the driver and took an access violation.
			// The layout defines the binding's type, and binding numbers are unique within it, so the
			// number alone names the descriptor.
			const DescriptorSetLayoutBinding* declared = nullptr;
			for (const auto& b : set->layout.bindings) {
				if (b.binding == w.binding) {
					declared = &b;
					break;
				}
			}
			if (!declared) {
				RhiLog::error("updateDescriptorSets: set has no binding %u", w.binding);
				continue;
			}
			if (!writeFits(w, *declared)) {
				continue;
			}
			const DescriptorType type = declared->type;

			if (set->bindings.use_count() > 1) {
				set->bindings = std::make_shared<GLDescriptorBindings>(*set->bindings);
			}
			GLDescriptorBindingData* slot = nullptr;
			for (auto& b : *set->bindings) {
				if (b.binding == w.binding) {
					slot = &b;
					break;
				}
			}
			if (!slot) {
				set->bindings->push_back({ w.binding, type, {}, {} });
				slot = &set->bindings->back();
			}

			switch (type)
			{
			case DescriptorType::UniformBufferDynamic:
			case DescriptorType::StorageBufferDynamic:
				if (std::any_of(w.buffers.begin(), w.buffers.end(), [](const DescriptorBufferInfo& b) { return b.range == 0; })) {
					// Vulkan needs the range, so it is required on both.
					RhiLog::error("updateDescriptorSets: dynamic binding %u needs a range", w.binding);
					break;
				}
				placeElements(slot->buffers, w.arrayElement, w.buffers);
				break;

			case DescriptorType::UniformBuffer:
			case DescriptorType::StorageBuffer:
				placeElements(slot->buffers, w.arrayElement, w.buffers);
				break;

			case DescriptorType::CombinedImageSampler:
			case DescriptorType::StorageImage:
				placeElements(slot->images, w.arrayElement, w.images);
				break;
			}
		}
	}


	void OpenGLRHI::cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets,
		uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount)
	{
		GLCommandList* list = recordingList(cmd);
		if (!list || !sets || setCount == 0) {
			return;
		}

		if (firstSet + setCount > CmdBindDescriptorSets::kMaxSets) {
			RhiLog::error("cmdBindDescriptorSets: sets %u..%u, at most %zu", firstSet, firstSet + setCount - 1, CmdBindDescriptorSets::kMaxSets);
			return;
		}
		for (uint32_t i = 0; i < setCount; ++i) {
			if (!getLive(m_descriptorSets, sets[i].id)) {
				RhiLog::error("OpenGLRHI: cmdBindDescriptorSets: set %u is not live; nothing bound", firstSet + i);
				return;
			}
		}
		CmdBindDescriptorSets rec;
		rec.layout = layout;
		rec.firstSet = static_cast<uint8_t>(firstSet);
		uint32_t nextOffset = 0;
		for (uint32_t i = 0; i < setCount; ++i) {
			const GLDescriptorSet* set = getLive(m_descriptorSets, sets[i].id);
			const auto setIndex = rec.setCount++;
			rec.sets[setIndex] = set->bindings;

			// As Vulkan takes them: the set's dynamic descriptors in ascending binding number, one offset each.
			std::array<const GLDescriptorBindingData*, CmdBindDescriptorSets::kMaxDynamic> dynamic{};
			size_t dynamicInSet = 0;
			for (const auto& binding : *set->bindings) {
				if (isDynamicDescriptor(binding.type) && dynamicInSet < dynamic.size()) {
					dynamic[dynamicInSet++] = &binding;
				}
			}
			std::sort(dynamic.begin(), dynamic.begin() + dynamicInSet, [](const auto* a, const auto* b) { return a->binding < b->binding; });
			for (size_t d = 0; d < dynamicInSet; ++d) {
				for (uint32_t element = 0; element < dynamic[d]->buffers.size(); ++element) {
					if (dynamicOffsets && nextOffset < dynamicOffsetCount && rec.dynamicCount < rec.dynamic.size()) {
						rec.dynamic[rec.dynamicCount++] = { setIndex, dynamic[d]->binding, element, dynamicOffsets[nextOffset] };
					}
					++nextOffset;
				}
			}
		}
		if (nextOffset != (dynamicOffsets ? dynamicOffsetCount : 0)) {
			RhiLog::error("cmdBindDescriptorSets: %u dynamic offsets for %u dynamic descriptors", dynamicOffsets ? dynamicOffsetCount : 0, nextOffset);
		}
		list->commands.emplace_back(std::move(rec));
	}

	void OpenGLRHI::execBindDescriptorSets(const CmdBindDescriptorSets& bind)
	{
		// Kept at the point of the pipeline whose layout they are bound with (the one bound last where none is given); put
		// on GL's units as a draw or a dispatch of that point needs them, by its pipeline's layout (drawPipeline).
		PipelineHandle layout = bind.layout;
		const GLGraphicsPipeline* gp = getLive(m_pipelines, layout.id);
		if (!gp) {
			layout = m_points[m_lastPoint].pipeline;
			gp = getLive(m_pipelines, layout.id);
		}
		if (!gp) {
			RhiLog::error("OpenGLRHI: cmdBindDescriptorSets with no pipeline to take the layout of; nothing bound");
			return;
		}
		auto& point = m_points[gp->isCompute ? 1 : 0];
		for (uint8_t setIndex = 0; setIndex < bind.setCount; ++setIndex) {
			const uint32_t number = bind.firstSet + setIndex;
			if (number >= kGLMaxSets || !bind.sets[setIndex]) {
				continue;
			}
			BoundSet& kept = point.sets[number];
			kept.bindings = bind.sets[setIndex];
			kept.number = number;
			kept.dynamicCount = 0;
			for (uint8_t d = 0; d < bind.dynamicCount; ++d) {
				if (bind.dynamic[d].set == setIndex) {
					kept.dynamic[kept.dynamicCount++] = bind.dynamic[d];
				}
			}
			point.dirtySets |= 1u << number;
		}
	}

	void OpenGLRHI::applySet(const BoundSet& kept, const GLGraphicsPipeline& pipeline)
	{
		const GLGraphicsPipeline* gp = &pipeline;
		if (!kept.bindings) {
			return;
		}
		const auto& bindings = *kept.bindings;
		const uint32_t setNumber = kept.number;
		const auto dynamicOffset = [&](const GLDescriptorBindingData& b, uint32_t element) -> uint32_t {
			for (uint8_t d = 0; d < kept.dynamicCount; ++d) {
				const auto& entry = kept.dynamic[d];
				if (entry.binding == b.binding && entry.element == element) {
					return entry.offset;
				}
			}
			return 0;
		};
		// Each binding at its unit and an array's elements at the units after it, as its program finds them (bindUnits).
		for (const auto& b : bindings)
		{
			const int32_t base = gp->units.of(setNumber, b.binding);
			if (base < 0) {
				continue;
			}
			const auto at = static_cast<GLuint>(base);
			switch (b.type)
			{
			case DescriptorType::UniformBuffer:
				for (uint32_t i = 0; i < b.buffers.size(); ++i)
				{
					const auto* glb = getLive(m_buffers, b.buffers[i].buffer.id);
					if (!glb)
						continue;
					glBindBufferBase(GL_UNIFORM_BUFFER, at + i, glb->id);
				}
				break;

			case DescriptorType::StorageBuffer:
				for (uint32_t i = 0; i < b.buffers.size(); ++i)
				{
					const auto* glb = getLive(m_buffers, b.buffers[i].buffer.id);
					if (!glb)
						continue;
					glBindBufferBase(GL_SHADER_STORAGE_BUFFER, at + i, glb->id);
				}
				break;

			case DescriptorType::UniformBufferDynamic:
			case DescriptorType::StorageBufferDynamic:
				for (uint32_t i = 0; i < b.buffers.size(); ++i)
				{
					const auto& info = b.buffers[i];
					const auto* glb = getLive(m_buffers, info.buffer.id);
					if (!glb)
						continue;
					glBindBufferRange(b.type == DescriptorType::UniformBufferDynamic ? GL_UNIFORM_BUFFER : GL_SHADER_STORAGE_BUFFER,
						at + i, glb->id, static_cast<GLintptr>(info.offset + dynamicOffset(b, i)), static_cast<GLsizeiptr>(info.range));
				}
				break;

			case DescriptorType::CombinedImageSampler:
				for (uint32_t i = 0; i < b.images.size(); ++i)
				{
					const auto& img = b.images[i];
					if (const auto* t = getLive(textures, img.texture.id))
					{
						const uint32_t unit = at + i;
						glActiveTexture(GL_TEXTURE0 + unit);
						glBindTexture(ToOpenglTargetType(t->desc.dimension), t->id);

						const auto* samp = getLive(samplers, img.sampler.id);
						glBindSampler(unit, samp ? samp->id : isIntegerFormat(t->desc.format) ? m_defaultIntegerSampler : m_defaultSampler);
					}
				}
				break;

			// An image unit, a number apart from the texture units.
			case DescriptorType::StorageImage:
				for (uint32_t i = 0; i < b.images.size(); ++i)
				{
					const auto& img = b.images[i];
					if (const auto* t = getLive(textures, img.texture.id))
					{
						const bool layered = t->desc.dimension == TextureDimension::Array || t->desc.dimension == TextureDimension::Cube
							|| t->desc.dimension == TextureDimension::Tex3D;
						glBindImageTexture(at + i, t->id, static_cast<GLint>(img.mipLevel), layered ? GL_TRUE : GL_FALSE, 0,
							GL_READ_WRITE, static_cast<GLenum>(ToGLInternalFormat(t->desc.format)));
						m_storageImagesBound = true;
					}
				}
				break;
			}
		}
	}


	PipelineHandle OpenGLRHI::createGraphicsPipeline(const GraphicsPipelineDesc& desc)
	{
		if (desc.shaders.vertex.id == UINT32_MAX ||
			desc.shaders.fragment.id == UINT32_MAX)
		{
			RhiLog::fatal("OpenGLRHI::createGraphicsPipeline: vertex/fragment shader is required");
			return {};
		}
		GLGraphicsPipeline pipeline{};
		pipeline.desc = desc;
		for (const auto layout : desc.descriptorSetLayouts) {
			const auto* live = getLive(m_descriptorSetLayouts, layout.id);
			pipeline.setLayouts.push_back(live ? live->desc : DescriptorSetLayoutDesc{});
		}
		const auto* vertex = getLive(m_shaders, desc.shaders.vertex.id);
		const auto* fragment = getLive(m_shaders, desc.shaders.fragment.id);
		pipeline.label = pipelineLabel(vertex ? vertex->desc.name : std::string(), fragment ? fragment->desc.name : std::string());
		PipelineHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createGraphicsPipeline");
			drainAsked();
			if (!makeGraphicsPipeline(pipeline)) {
				return {};
			}
			handle.id = m_pipelines.store(std::move(pipeline));
			return handle;
		}
		handle.id = m_pipelines.store(std::move(pipeline));
		setMade(handle.id, PipelineMade::Pending);
		m_mailbox.post([this, id = handle.id] {
			if (GLGraphicsPipeline* made = getLive(m_pipelines, id)) {
				setMade(id, makeGraphicsPipeline(*made) ? PipelineMade::Made : PipelineMade::Failed);
			}
		});
		return handle;
	}

	void OpenGLRHI::setMade(const uint32_t id, const PipelineMade made) {
		std::lock_guard lock(m_madeMutex);
		m_made[id] = made;
	}

	RenderHardwareInterface::PipelineMade OpenGLRHI::pipelineMade(const PipelineHandle pipeline) const {
		if (!pipeline) {
			return PipelineMade::Failed;
		}
		std::lock_guard lock(m_madeMutex);
		const auto it = m_made.find(pipeline.id);
		return it == m_made.end() ? PipelineMade::Made : it->second;
	}

	bool OpenGLRHI::makeGraphicsPipeline(GLGraphicsPipeline& gp)
	{
		const GraphicsPipelineDesc& desc = gp.desc;
		const std::vector<ShaderModuleHandle> modules{ desc.shaders.vertex, desc.shaders.fragment, desc.shaders.geometry,
			desc.shaders.tessControl, desc.shaders.tessEval };
		const GLuint program = linkProgram(modules, false);
		if (program == 0) {
			return false;
		}
		gp.programId = program;
		if (!bindUnits(gp, modules)) {
			glDeleteProgram(program);
			gp.programId = 0;
			return false;
		}

		gp.primitiveGL = ToGLTopology(desc.topology);
		gp.cullModeGL = ToGLCullMode(desc.cullMode);
		gp.frontFaceGL = ToGLFrontFace(desc.frontFace);
		gp.fillModeGL = ToGLFillMode(desc.fillMode);
		if (desc.shaders.tessEval.id != UINT32_MAX) {
			gp.patchControlPoints = (std::max)(1u, desc.patchControlPoints);
			gp.primitiveGL = GL_PATCHES;
		}

		const DepthRule depth = depthRule(desc.depthStencilState);
		gp.depthTestEnabled = depth.test;
		gp.depthWriteEnabled = depth.write;
		gp.depthFuncGL = ToGLCompareFunc(depth.compare);

		gp.blendEnabled = desc.blend.enabled;
		gp.blendSrcGL = ToGLBlendFactor(desc.blend.srcColor);
		gp.blendDstGL = ToGLBlendFactor(desc.blend.dstColor);
		gp.blendSrcAlphaGL = ToGLBlendFactor(desc.blend.srcAlpha.value_or(desc.blend.srcColor));
		gp.blendDstAlphaGL = ToGLBlendFactor(desc.blend.dstAlpha.value_or(desc.blend.dstColor));


		// ------------ НОВОЕ: создаём VAO и настраиваем layout ------------
		glCreateVertexArrays(1, &gp.vaoId);
		// Bound while it is configured: some drivers (Intel, GL 4.6) apply glVertexArrayAttribIFormat to the
		// currently bound VAO instead of the one named, so an integer attribute such as bone ids stayed a
		// float at offset 0 and every skinned vertex collapsed -- silently, on OpenGL only.
		glBindVertexArray(gp.vaoId);

		const auto& layout = desc.layout;

		// 1) binding'и: stride + divisor
		for (const VertexBindingDesc& b : layout.bindings)
		{
			// stride пока можем взять отсюда, буфер подцепим позже через bindVertexBuffer
			// divisor: instancing
			GLuint divisor = (b.inputRate == VertexInputRate::PerInstance) ? 1u : 0u;
			glVertexArrayBindingDivisor(gp.vaoId, b.binding, divisor);
		}

		// 2) атрибуты: location, binding, формат, offset
		for (const VertexAttributeDesc& a : layout.attributes)
		{
			glEnableVertexArrayAttrib(gp.vaoId, a.location);

			// Привязка атрибута к binding-слоту
			glVertexArrayAttribBinding(gp.vaoId, a.location, a.binding);

			// Формат: float / int / uint – зависит от VertexFormat
			GLenum type = toGLType(a.format);
			GLint  size = toGLSize(a.format);
			// The 16-bit formats read as -1..1 or 0..1 are normalized whatever the attribute says.
			const bool normParts = a.format == VertexFormat::Short4Norm || a.format == VertexFormat::UShort4Norm;
			GLboolean normalized = a.normalized || normParts ? GL_TRUE : GL_FALSE;
			
			if (isInteger(a.format))
			{
				glVertexArrayAttribIFormat(
					gp.vaoId,
					a.location,
					size,
					type,
					a.offset
				);
			}
			else
			{
				glVertexArrayAttribFormat(
					gp.vaoId,
					a.location,
					size,
					type,
					normalized,
					a.offset
				);
			}
		}
		glBindVertexArray(0);
		return true;
	}

	PipelineHandle OpenGLRHI::createComputePipeline(const ComputePipelineDesc& desc)
	{
		if (desc.compute.id == UINT32_MAX) {
			RhiLog::fatal("OpenGLRHI::createComputePipeline: compute shader is required");
			return {};
		}
		const GLShaderModule* mod = getLive(m_shaders, desc.compute.id);
		if (!mod) {
			RhiLog::fatal("OpenGLRHI::createComputePipeline: invalid compute shader");
			return {};
		}
		GLGraphicsPipeline pipeline{};
		pipeline.isCompute = true;
		pipeline.computeShader = desc.compute;
		for (const auto layout : desc.descriptorSetLayouts) {
			const auto* live = getLive(m_descriptorSetLayouts, layout.id);
			pipeline.setLayouts.push_back(live ? live->desc : DescriptorSetLayoutDesc{});
		}
		pipeline.label = pipelineLabel(mod->desc.name);
		PipelineHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createComputePipeline");
			drainAsked();
			if (!makeComputePipeline(pipeline)) {
				return {};
			}
			handle.id = m_pipelines.store(std::move(pipeline));
			return handle;
		}
		handle.id = m_pipelines.store(std::move(pipeline));
		setMade(handle.id, PipelineMade::Pending);
		m_mailbox.post([this, id = handle.id] {
			if (GLGraphicsPipeline* made = getLive(m_pipelines, id)) {
				setMade(id, makeComputePipeline(*made) ? PipelineMade::Made : PipelineMade::Failed);
			}
		});
		return handle;
	}

	bool OpenGLRHI::makeComputePipeline(GLGraphicsPipeline& pipeline)
	{
		const GLShaderModule* mod = getLive(m_shaders, pipeline.computeShader.id);
		if (!mod || mod->id == 0) {
			RhiLog::fatal("OpenGLRHI::createComputePipeline: invalid compute shader");
			return false;
		}
		pipeline.programId = linkProgram({ pipeline.computeShader }, true);
		if (pipeline.programId != 0 && !bindUnits(pipeline, { pipeline.computeShader })) {
			glDeleteProgram(pipeline.programId);
			pipeline.programId = 0;
		}
		return pipeline.programId != 0;
	}

	bool OpenGLRHI::bindUnits(GLGraphicsPipeline& pipeline, const std::vector<ShaderModuleHandle>& modules)
	{
		// Uniform buffers, storage buffers, textures, storage images: each kind's units counted apart, the last uniform
		// buffer one the push constants' and the storage buffers below the pixel cost view's.
		enum Kind { Uniform, Storage, Texture, Image, Kinds };
		const char* const kindNames[Kinds] = { "uniform buffer", "storage buffer", "texture", "storage image" };
		const int32_t limits[Kinds] = { m_maxUniformUnits - 1, (std::min)(m_maxStorageUnits, static_cast<int32_t>(kPixelCostBinding)),
			m_maxTextureUnits, m_maxImageUnits };
		const auto kindOf = [](const DescriptorType type) {
			switch (type) {
			case DescriptorType::StorageBuffer:
			case DescriptorType::StorageBufferDynamic: return Storage;
			case DescriptorType::CombinedImageSampler: return Texture;
			case DescriptorType::StorageImage: return Image;
			default: return Uniform;
			}
		};
		const char* label = pipeline.label ? pipeline.label : "a pipeline";
		if (pipeline.setLayouts.size() > kGLMaxSets) {
			RhiLog::error("OpenGLRHI: %s has %zu sets, at most %u", label, pipeline.setLayouts.size(), kGLMaxSets);
			return false;
		}
		pipeline.units = {};
		int32_t next[Kinds] = {};
		for (uint32_t set = 0; set < pipeline.setLayouts.size(); ++set) {
			std::vector<const DescriptorSetLayoutBinding*> sorted;
			for (const auto& binding : pipeline.setLayouts[set].bindings) {
				sorted.push_back(&binding);
			}
			std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->binding < b->binding; });
			auto& row = pipeline.units.unit[set];
			for (const auto* binding : sorted) {
				if (row.size() <= binding->binding) {
					row.resize(binding->binding + 1u, -1);
				}
				const Kind kind = kindOf(binding->type);
				row[binding->binding] = next[kind];
				next[kind] += static_cast<int32_t>((std::max)(1u, binding->count));
				if (next[kind] > limits[kind]) {
					RhiLog::error("OpenGLRHI: %s takes %d %s units, the device has %d", label, next[kind], kindNames[kind], limits[kind]);
					return false;
				}
			}
		}

		// What its stages use that its layouts do not give, said as on Vulkan; the pixel cost view's set is the RHI's own.
		std::vector<std::vector<SpirvResource>> kept;
		std::vector<SpirvStage> stages;
		kept.reserve(modules.size());
		for (const auto handle : modules) {
			const GLShaderModule* mod = handle.id != UINT32_MAX ? getLive(m_shaders, handle.id) : nullptr;
			if (!mod) {
				continue;
			}
			auto& resources = kept.emplace_back();
			std::copy_if(mod->resources.begin(), mod->resources.end(), std::back_inserter(resources),
				[](const SpirvResource& resource) { return resource.set != kPixelCostSet; });
			stages.push_back({ mod->desc.stage, mod->desc.name.c_str(), &resources });
		}
		std::vector<const DescriptorSetLayoutDesc*> descs;
		for (const auto& layout : pipeline.setLayouts) {
			descs.push_back(&layout);
		}
		if (const auto lines = layoutMismatches(stages, descs); !lines.empty()) {
			std::string message;
			for (const auto& line : lines) {
				message += (message.empty() ? "" : "; ") + line;
			}
			RhiLog::error("OpenGLRHI: layout mismatch: %s (pipeline %s)", message.c_str(), label);
		}

		// Each resource its modules declare moved to its unit, found in the program by its name; one the program does not
		// use is not there and needs none.
		const GLuint program = pipeline.programId;
		std::unordered_set<std::string> placed;
		for (const auto handle : modules) {
			const GLShaderModule* mod = handle.id != UINT32_MAX ? getLive(m_shaders, handle.id) : nullptr;
			if (!mod) {
				continue;
			}
			if (!mod->pushBlock.empty()) {
				placed.insert(mod->pushBlock);
			}
			for (const SpirvResource& resource : mod->resources) {
				const int32_t base = pipeline.units.of(resource.set, resource.binding);
				if (base < 0) {
					continue;
				}
				placed.insert(resource.name);
				if (resource.name.empty()) {
					RhiLog::error("OpenGLRHI: %s: set %u binding %u has no name to be found by", mod->desc.name.c_str(), resource.set,
						resource.binding);
					continue;
				}
				const uint32_t count = (std::max)(1u, resource.count);
				for (uint32_t element = 0; element < count; ++element) {
					const std::string name = count > 1 ? resource.name + "[" + std::to_string(element) + "]" : resource.name;
					const auto unit = static_cast<GLuint>(base) + element;
					switch (resource.kind) {
					case SpirvResourceKind::UniformBuffer:
						if (const GLuint index = glGetProgramResourceIndex(program, GL_UNIFORM_BLOCK, name.c_str()); index != GL_INVALID_INDEX) {
							glUniformBlockBinding(program, index, unit);
						}
						break;
					case SpirvResourceKind::StorageBuffer:
						if (const GLuint index = glGetProgramResourceIndex(program, GL_SHADER_STORAGE_BLOCK, name.c_str()); index != GL_INVALID_INDEX) {
							glShaderStorageBlockBinding(program, index, unit);
						}
						break;
					case SpirvResourceKind::Texture:
					case SpirvResourceKind::StorageImage:
						if (const GLint location = glGetUniformLocation(program, name.c_str()); location >= 0) {
							glProgramUniform1i(program, location, static_cast<GLint>(unit));
						}
						break;
					default:
						break;
					}
				}
			}
			if (!mod->pushBlock.empty()) {
				if (const GLuint index = glGetProgramResourceIndex(program, GL_UNIFORM_BLOCK, mod->pushBlock.c_str()); index != GL_INVALID_INDEX) {
					glUniformBlockBinding(program, index, m_pushConstantPos);
				}
			}
		}

		// What the program has that its stages' SPIR-V does not use (a block only a function no one calls reads: the driver
		// may keep it, the SPIR-V compiler does not): no set gives it, and it would sit at the text's place holder
		// (sfe.glsl), unit 0, on one a set gives. It goes to the unit of its kind past the layout's, where it reads none of
		// them; the pixel cost view's block is the RHI's own (kPixelCostBinding). One the stages do use is a layout
		// mismatch, said above.
		const auto baseName = [](std::string name) {
			if (const auto open = name.find('['); open != std::string::npos) {
				name.resize(open);
			}
			return name;
		};
		const auto spare = [&](const Kind kind, const char* name) -> int32_t {
			if (next[kind] < limits[kind]) {
				return next[kind];
			}
			RhiLog::error("OpenGLRHI: %s: %s, which no set gives, has no %s unit past the layout's to go to", label, name,
				kindNames[kind]);
			return -1;
		};
		for (const GLenum blockKind : { GL_UNIFORM_BLOCK, GL_SHADER_STORAGE_BLOCK }) {
			GLint count = 0;
			glGetProgramInterfaceiv(program, blockKind, GL_ACTIVE_RESOURCES, &count);
			for (GLint index = 0; index < count; ++index) {
				char name[256] = {};
				glGetProgramResourceName(program, blockKind, static_cast<GLuint>(index), sizeof(name), nullptr, name);
				const GLenum property = GL_BUFFER_BINDING;
				GLint binding = -1;
				glGetProgramResourceiv(program, blockKind, static_cast<GLuint>(index), 1, &property, 1, nullptr, &binding);
				if (placed.contains(baseName(name))
					|| (blockKind == GL_SHADER_STORAGE_BLOCK && binding == static_cast<GLint>(kPixelCostBinding))) {
					continue;
				}
				if (const int32_t unit = spare(blockKind == GL_UNIFORM_BLOCK ? Uniform : Storage, name); unit >= 0) {
					if (blockKind == GL_UNIFORM_BLOCK) {
						glUniformBlockBinding(program, static_cast<GLuint>(index), static_cast<GLuint>(unit));
					}
					else {
						glShaderStorageBlockBinding(program, static_cast<GLuint>(index), static_cast<GLuint>(unit));
					}
				}
			}
		}
		{
			GLint count = 0;
			glGetProgramInterfaceiv(program, GL_UNIFORM, GL_ACTIVE_RESOURCES, &count);
			for (GLint index = 0; index < count; ++index) {
				const GLenum properties[4] = { GL_TYPE, GL_BLOCK_INDEX, GL_LOCATION, GL_ARRAY_SIZE };
				GLint values[4] = {};
				glGetProgramResourceiv(program, GL_UNIFORM, static_cast<GLuint>(index), 4, properties, 4, nullptr, values);
				const int kindOfUniform = unitKindOfType(static_cast<GLenum>(values[0]));
				if (values[1] != -1 || kindOfUniform == 0 || values[2] < 0) {
					continue;
				}
				char name[256] = {};
				glGetProgramResourceName(program, GL_UNIFORM, static_cast<GLuint>(index), sizeof(name), nullptr, name);
				if (placed.contains(baseName(name))) {
					continue;
				}
				if (const int32_t unit = spare(kindOfUniform == 1 ? Texture : Image, name); unit >= 0) {
					const std::vector<GLint> units(static_cast<size_t>((std::max)(1, values[3])), unit);
					glProgramUniform1iv(program, values[2], static_cast<GLsizei>(units.size()), units.data());
				}
			}
		}
		return true;
	}

	void OpenGLRHI::reflectModule(GLShaderModule& module) const
	{
		const RhiHost* h = host();
		const auto cacheDir = h ? h->shaderCacheDir() : std::filesystem::path{};
		const auto code = compileSpirv(module.desc.stage, module.desc.name, module.desc.source, cacheDir);
		auto reflection = reflectSpirv(code);
		module.resources = std::move(reflection.resources);
		module.pushBlock = std::move(reflection.pushBlock);
		module.text = shaderTextKey(module.desc.source);
		module.driverText = glslForOpenGl(module.desc.stage, module.desc.name, module.desc.source, cacheDir);
	}

	GLuint OpenGLRHI::linkProgram(const std::vector<ShaderModuleHandle>& modules, const bool compute)
	{
		const GLuint program = glCreateProgram();
		if (program == 0) {
			RhiLog::fatal("OpenGLRHI: glCreateProgram failed");
			return 0;
		}
		std::vector<GLuint> attached;
		for (const auto handle : modules) {
			const GLShaderModule* mod = handle.id != UINT32_MAX ? getLive(m_shaders, handle.id) : nullptr;
			if (mod && mod->id != 0) {
				glAttachShader(program, mod->id);
				attached.push_back(mod->id);
			}
		}
		glLinkProgram(program);
		GLint linkStatus = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
		if (!linkStatus) {
			GLint logLen = 0;
			glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLen);
			std::string log;
			log.resize(static_cast<size_t>(logLen));
			glGetProgramInfoLog(program, logLen, nullptr, log.data());
			std::string names;
			for (const auto handle : modules) {
				if (const GLShaderModule* mod = handle.id != UINT32_MAX ? getLive(m_shaders, handle.id) : nullptr) {
					names += (names.empty() ? "" : ", ") + mod->desc.name;
				}
			}
			RhiLog::fatal("OpenGLRHI: link of %s failed:\n%s", names.c_str(), log.c_str());
			glDeleteProgram(program);
			return 0;
		}
		// Its blocks and textures are moved to the pipeline's units by bindUnits.
		for (const GLuint shader : attached) {
			glDetachShader(program, shader);
		}
		return program;
	}

	size_t OpenGLRHI::reloadShaders()
	{
		SFE_GL_CONTEXT_HERE("reloadShaders");
		drainAsked();
		const RhiHost* h = host();
		if (!h) {
			return 0;
		}
		std::vector<uint32_t> remade;
		m_shaders.forEachLive([&](const uint32_t id, GLShaderModule& shader) {
			if (shader.desc.name.empty()) {
				return;
			}
			auto source = h->loadShaderSource(shader.desc.name);
			if (source.empty() || shaderTextKey(source) == shader.text) {
				return;
			}
			const auto driverText = glslForOpenGl(shader.desc.stage, shader.desc.name, source, h->shaderCacheDir());
			if (driverText.empty()) {
				RhiLog::error("OpenGLRHI: %s does not compile; the old one stays", shader.desc.name.c_str());
				return;
			}
			const GLuint fresh = glCreateShader(toGLShaderStage(shader.desc.stage));
			const char* text = driverText.c_str();
			glShaderSource(fresh, 1, &text, nullptr);
			glCompileShader(fresh);
			GLint success = 0;
			glGetShaderiv(fresh, GL_COMPILE_STATUS, &success);
			if (!success) {
				GLint logLength = 0;
				glGetShaderiv(fresh, GL_INFO_LOG_LENGTH, &logLength);
				std::string log(static_cast<size_t>((std::max)(logLength, 1)), '\0');
				glGetShaderInfoLog(fresh, logLength, nullptr, log.data());
				RhiLog::error("OpenGLRHI: %s does not compile; the old one stays:\n%s", shader.desc.name.c_str(), log.c_str());
				glDeleteShader(fresh);
				return;
			}
			glDeleteShader(shader.id);
			shader.id = fresh;
			shader.desc.source = std::move(source);
			reflectModule(shader);
			shader.desc.source = {};
			shader.driverText = {};
			remade.push_back(id); // its handle's id, generation and all, as the pipelines hold it
		});
		if (remade.empty()) {
			return 0;
		}
		const auto uses = [&](const ShaderModuleHandle handle) {
			return handle.id != UINT32_MAX && std::find(remade.begin(), remade.end(), handle.id) != remade.end();
		};
		m_pipelines.forEachLive([&](const uint32_t id, GLGraphicsPipeline& pipeline) {
			const auto& shaders = pipeline.desc.shaders;
			const bool affected = pipeline.isCompute ? uses(pipeline.computeShader)
				: uses(shaders.vertex) || uses(shaders.fragment) || uses(shaders.geometry) || uses(shaders.tessControl) || uses(shaders.tessEval);
			if (!affected) {
				return;
			}
			const std::vector<ShaderModuleHandle> modules = pipeline.isCompute ? std::vector<ShaderModuleHandle>{ pipeline.computeShader }
				: std::vector<ShaderModuleHandle>{ shaders.vertex, shaders.fragment, shaders.geometry, shaders.tessControl, shaders.tessEval };
			const GLuint program = linkProgram(modules, pipeline.isCompute);
			if (program == 0) {
				return;
			}
			const GLuint old = pipeline.programId;
			pipeline.programId = program;
			if (!bindUnits(pipeline, modules)) {
				glDeleteProgram(program);
				pipeline.programId = old;
				return;
			}
			glDeleteProgram(old);
			pipeline.uniformLocations.clear();
			setMade(id, PipelineMade::Made);
		});
		// Whatever was bound is put on again at the next draw, its sets at the units its program now has.
		m_appliedPipeline = {};
		m_unitsPipeline = {};
		glUseProgram(0);
		return remade.size();
	}

	void OpenGLRHI::destroyGraphicsPipeline(PipelineHandle pipeline)
	{
		onDevice([this, pipeline] { releasePipeline(pipeline); });
	}

	void OpenGLRHI::releasePipeline(PipelineHandle pipeline)
	{
		SFE_GL_CONTEXT_HERE("destroyGraphicsPipeline");
		{
			std::lock_guard lock(m_madeMutex);
			m_made.erase(pipeline.id);
		}
		GLGraphicsPipeline* gp = getLive(m_pipelines, pipeline.id);
		if (!gp) {
			return;
		}

		for (auto& point : m_points) {
			if (point.pipeline.id == pipeline.id) {
				point.pipeline = {};
			}
		}
		if (m_unitsPipeline.id == pipeline.id) {
			m_unitsPipeline = {};
		}
		if (m_appliedPipeline.id == pipeline.id) {
			m_appliedPipeline = {};
			m_vertexInputVao = 0;
			glUseProgram(0);
			glBindVertexArray(0);
		}

		if (gp->programId != 0) {
			glDeleteProgram(gp->programId);
		}
		if (gp->vaoId != 0) {
			glDeleteVertexArrays(1, &gp->vaoId);
		}
		m_pipelines.recycle(pipeline.id);
	}

	void GLAPIENTRY glDebugCallback(GLenum source, GLenum type, GLuint id,
		GLenum severity, GLsizei length,
		const GLchar* message, const void* userParam)
	{
		// Notifications are chatty driver bookkeeping ("buffer will use VIDEO memory"), and this
		// logger routes errors to sfe_fatal.log -- only report things worth reading. An error is as
		// Vulkan's validation layer and Direct3D's debug layer name theirs: fatal; undefined behaviour and what other
		// drivers may refuse an error; the driver's advice on speed (a hint, a transfer waiting for drawing) a warning.
		if (severity == GL_DEBUG_SEVERITY_NOTIFICATION) {
			return;
		}
		// With where it was: GL's own text names no pass or shader.
		std::string text = message;
		if (g_glTarget) {
			text += std::string(" (drawing into ") + g_glTarget + (g_glPipeline ? std::string(" by ") + g_glPipeline : std::string()) + ")";
		}
		else if (g_glPipeline) {
			text += std::string(" (outside a pass, after ") + g_glPipeline + ")";
		}
		// Each kind the first time with the calls it came from (synchronous output: the call is on the stack), the driver's
		// own left out: those of a source file, the first six.
		static std::unordered_set<GLuint> told;
		if (told.insert(id).second) {
			int shown = 0;
			for (const auto& call : std::stacktrace::current(1, 40)) {
				if (call.source_file().empty()) {
					continue;
				}
				text += "\n    " + call.description() + " " + call.source_file() + ":" + std::to_string(call.source_line());
				if (++shown == 6) {
					break;
				}
			}
		}
		if (type == GL_DEBUG_TYPE_ERROR) {
			RhiLog::fatal("OpenGL validation: %s", text.c_str());
		}
		else if (type == GL_DEBUG_TYPE_PERFORMANCE || type == GL_DEBUG_TYPE_OTHER || type == GL_DEBUG_TYPE_MARKER
			|| type == GL_DEBUG_TYPE_PUSH_GROUP || type == GL_DEBUG_TYPE_POP_GROUP) {
			RhiLog::warning("OpenGL validation: %s", text.c_str());
		}
		else {
			RhiLog::error("OpenGL validation: %s", text.c_str());
		}
	}

	void InitGLDebug()
	{
		glEnable(GL_DEBUG_OUTPUT);
		glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
		glDebugMessageCallback(glDebugCallback, nullptr);
		glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE,
			0, nullptr, GL_TRUE);
	}

	bool OpenGLRHI::init() {
		bindDeviceThread();
		if (m_inited) {
			return true;
		}

		const RhiSurface surface = hostSurface();
		if (!surface.window) {
			RhiLog::fatal("Try to initialize render without context, forgot to call createWindow?");
			return false;
		}
		glfwMakeContextCurrent(surface.window);
		// Created here, on the thread that owns the window: GLFW creates windows on that thread only.
		glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
		m_uploadContext = glfwCreateWindow(1, 1, "rhi upload context", nullptr, surface.window);
		glfwDefaultWindowHints();
		glfwMakeContextCurrent(surface.window);
		if (!m_uploadContext) {
			RhiLog::error("OpenGLRHI: failed to create the shared upload context: writes off the device's thread will fail");
		}
		// Each asked only of what the one before found: no GL call before its functions are loaded.
		const bool loaded = gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) != 0;
		RhiLog::check(loaded, "Failed to initialize GLAD");
		// GPU-driven rendering draws through glMultiDrawElementsIndirectCount, which is core only from 4.6.
		const bool core = loaded && GLAD_GL_VERSION_4_6;
		if (loaded && !core) {
			RhiLog::fatal("OpenGLRHI: OpenGL 4.6 required, context is %d.%d", GLVersion.major, GLVersion.minor);
		}
		// Intel's Windows driver reports 4.6 but exports the entry point only under its ARB name.
		if (core && !glad_glMultiDrawElementsIndirectCount) {
			glad_glMultiDrawElementsIndirectCount = reinterpret_cast<PFNGLMULTIDRAWELEMENTSINDIRECTCOUNTPROC>(
				glfwGetProcAddress("glMultiDrawElementsIndirectCountARB"));
			RhiLog::check(glad_glMultiDrawElementsIndirectCount != nullptr, "OpenGLRHI: glMultiDrawElementsIndirectCount is not exported by the driver");
		}
		// A context without what the engine draws with is no device: the upload context let go of, nothing else made yet.
		if (!core || !glad_glMultiDrawElementsIndirectCount) {
			if (m_uploadContext) {
				glfwDestroyWindow(m_uploadContext);
				m_uploadContext = nullptr;
			}
			return false;
		}
		if (const auto* renderer = glGetString(GL_RENDERER)) {
			m_deviceName = reinterpret_cast<const char*>(renderer);
		}
		{
			GLint extensions = 0;
			glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
			for (GLint i = 0; i < extensions; ++i) {
				const auto* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
				if (name && std::strcmp(name, "GL_ARB_shader_clock") == 0) {
					m_shaderClock = true;
				}
				else if (name && std::strcmp(name, "GL_NVX_gpu_memory_info") == 0) {
					constexpr GLenum kDedicatedKiB = 0x9047; // GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX
					GLint kib = 0;
					glGetIntegerv(kDedicatedKiB, &kib);
					m_deviceMemory = static_cast<uint64_t>((std::max)(kib, 0)) * 1024;
				}
			}
		}
		glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &m_maxUniformUnits);
		glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &m_maxStorageUnits);
		glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &m_maxTextureUnits);
		glGetIntegerv(GL_MAX_IMAGE_UNITS, &m_maxImageUnits);
		m_pushConstantPos = static_cast<GLuint>((std::max)(0, m_maxUniformUnits - 1));
		m_inited = true;

		// The driver's diagnostics only when asked for, as Vulkan's validation layer (STELFAR_VALIDATION=1):
		// GL_DEBUG_OUTPUT_SYNCHRONOUS costs real frame time. It must stay below GLAD -- the entry points are null until
		// then, which is why calling it any earlier crashed on the first glEnable. The main context's alone.
		if (std::getenv("STELFAR_VALIDATION")) {
			InitGLDebug();
		}


		glViewport(0, 0, surface.renderWidth, surface.renderHeight);
		glClearColor(0,0,0,0);
		glEnable(GL_CULL_FACE);
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_LESS);
		glClearDepth(1.f);
		// Vulkan cube sampling is always seamless; without this a linear sample near a face edge filters
		// inside one face on OpenGL.
		glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
		// On by default in OpenGL alone: a colour drawn into a target of fewer bits than it may be dithered, which no
		// other backend does.
		glDisable(GL_DITHER);
		for (auto [sampler, integer] : { std::pair{ &m_defaultSampler, false }, std::pair{ &m_defaultIntegerSampler, true } }) {
			glGenSamplers(1, sampler);
			glSamplerParameteri(*sampler, GL_TEXTURE_MIN_FILTER, integer ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR);
			glSamplerParameteri(*sampler, GL_TEXTURE_MAG_FILTER, integer ? GL_NEAREST : GL_LINEAR);
			for (const GLenum wrap : { GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R }) {
				glSamplerParameteri(*sampler, wrap, GL_CLAMP_TO_EDGE);
			}
		}
		for (auto& frame : mGpuFrames) {
			glGenQueries(1, &frame.start);
			glGenQueries(1, &frame.end);
			glGenQueries(kMaxGpuMarks, frame.marks);
		}
		// 4 MB chunks, as Vulkan's and Direct3D 12's: a level of a 2K map in one.
		m_uploads = std::make_unique<UploadArena>(4u << 20,
			[this](const size_t size, UploadArena::Chunk& out) { return makeUploadChunk(size, out); },
			[this](UploadArena::Chunk& chunk) { freeUploadChunk(chunk); });
		return true;
	}

	bool OpenGLRHI::makeUploadChunk(const size_t size, UploadArena::Chunk& out)
	{
		// A buffer mapped for good, written by any thread and copied from by the device's. Made off the device's thread
		// on the upload context, which shares objects with the device's, and finished there before the device's uses it.
		const bool device = onDeviceThread();
		std::unique_lock lock(m_uploadContextMutex, std::defer_lock);
		if (!device) {
			if (!m_uploadContext) {
				return false;
			}
			lock.lock();
			glfwMakeContextCurrent(m_uploadContext);
			if (!m_uploadContextDebug && std::getenv("STELFAR_VALIDATION")) {
				InitGLDebug();
				m_uploadContextDebug = true;
			}
		}
		const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
		GLuint buffer = 0;
		glCreateBuffers(1, &buffer);
		void* data = nullptr;
		if (buffer != 0) {
			glNamedBufferStorage(buffer, static_cast<GLsizeiptr>(size), nullptr, flags);
			data = glMapNamedBufferRange(buffer, 0, static_cast<GLsizeiptr>(size), flags);
			if (!data) {
				glDeleteBuffers(1, &buffer);
			}
		}
		if (!device) {
			glFinish();
			glfwMakeContextCurrent(nullptr);
		}
		if (!data) {
			return false;
		}
		out.native = reinterpret_cast<void*>(static_cast<uintptr_t>(buffer));
		out.data = static_cast<uint8_t*>(data);
		out.size = size;
		return true;
	}

	void OpenGLRHI::freeUploadChunk(UploadArena::Chunk& chunk)
	{
		// The device's thread's (collect, cleanup): deleting a buffer unmaps it.
		const auto buffer = static_cast<GLuint>(reinterpret_cast<uintptr_t>(chunk.native));
		if (buffer != 0) {
			glDeleteBuffers(1, &buffer);
		}
		chunk = {};
	}

	void OpenGLRHI::waitIdle()
	{
		SFE_GL_CONTEXT_HERE("waitIdle");
		if (!m_inited) {
			return;
		}
		drainAsked();
		glFinish();
		// Every frame and every copy issued is done.
		for (auto& fence : mFrameFences) {
			if (fence) {
				glDeleteSync(static_cast<GLsync>(fence));
				fence = nullptr;
			}
		}
		for (const auto& fence : m_uploadFences) {
			glDeleteSync(static_cast<GLsync>(fence.sync));
		}
		m_uploadFences.clear();
		m_uploadsGiven = false;
		if (m_uploads) {
			m_uploads->collect(UINT64_MAX);
		}
	}

	void OpenGLRHI::cleanup()
	{
		if (m_inited) {
			// What was asked and not done is dropped, the upload chunks let go of while the device's context is current.
			m_mailbox.clear();
			for (const auto& fence : m_uploadFences) {
				glDeleteSync(static_cast<GLsync>(fence.sync));
			}
			m_uploadFences.clear();
			m_uploads.reset();
			if (m_uploadContext) {
				std::lock_guard lock(m_uploadContextMutex);
				glfwDestroyWindow(m_uploadContext);
				m_uploadContext = nullptr;
			}
			for (auto& frame : mGpuFrames) {
				if (frame.start) {
					glDeleteQueries(1, &frame.start);
					glDeleteQueries(1, &frame.end);
					glDeleteQueries(kMaxGpuMarks, frame.marks);
				}
				frame = {};
			}
			mGpuFrameOpen = false;
			for (auto& fence : mFrameFences) {
				if (fence) {
					glDeleteSync(static_cast<GLsync>(fence));
					fence = nullptr;
				}
			}
			for (GLuint* sampler : { &m_defaultSampler, &m_defaultIntegerSampler }) {
				if (*sampler) {
					glDeleteSamplers(1, sampler);
					*sampler = 0;
				}
			}
			// Freed with every other buffer below.
			m_transientBuffer = {};
			m_transientCapacity = 0;
			m_transientPieces.clear();
			m_transientUsed = 0;
			m_transientOverflow.clear();
			m_pendingBufferDestroys.clear();
			m_pipelines.forEachLive([](uint32_t, GLGraphicsPipeline& gp) {
				if (gp.programId != 0) {
					glDeleteProgram(gp.programId);
				}
				if (gp.vaoId != 0) {
					glDeleteVertexArrays(1, &gp.vaoId);
				}
			});
			framebuffers.forEachLive([](uint32_t, GLFramebuffer& fb) {
				if (fb.id != 0) {
					glDeleteFramebuffers(1, &fb.id);
				}
			});
			if (m_presentReadGlFbo != 0) {
				glDeleteFramebuffers(1, &m_presentReadGlFbo);
				m_presentReadGlFbo = 0;
				m_presentReadTexId = UINT32_MAX;
			}
			textures.forEachLive([](uint32_t, GLTexture& tex) {
				if (tex.id != 0) {
					glDeleteTextures(1, &tex.id);
				}
			});
			samplers.forEachLive([](uint32_t, GLSampler& samp) {
				if (samp.id != 0) {
					glDeleteSamplers(1, &samp.id);
				}
			});
			m_buffers.forEachLive([](uint32_t, GLBuffer& buf) {
				if (buf.id != 0) {
					glDeleteBuffers(1, &buf.id);
				}
			});
			m_shaders.forEachLive([](uint32_t, GLShaderModule& sh) {
				if (sh.id != 0) {
					glDeleteShader(sh.id);
				}
			});
			if (m_pushConstantUBO != 0) {
				glDeleteBuffers(1, &m_pushConstantUBO);
				m_pushConstantUBO = 0;
			}
		}

		textures.clear();
		samplers.clear();
		framebuffers.clear();
		m_buffers.clear();
		m_shaders.clear();
		m_pipelines.clear();
		m_renderPasses.clear();
		m_descriptorSets.clear();
		m_descriptorSetLayouts.clear();
		m_commandLists.clear();

		m_points = {};
		m_appliedPipeline = {};
		m_prevFramebuffer = 0;
		m_inited = false;
	}

	FramebufferHandle OpenGLRHI::createFramebuffer(const FramebufferDesc& desc)
	{
		GLFramebuffer framebuffer{};
		framebuffer.desc = desc;
		FramebufferHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createFramebuffer");
			drainAsked();
			if (!makeFramebuffer(framebuffer)) {
				return {};
			}
			handle.id = framebuffers.store(std::move(framebuffer));
			return handle;
		}
		handle.id = framebuffers.store(std::move(framebuffer));
		m_mailbox.post([this, id = handle.id] {
			if (GLFramebuffer* made = getLive(framebuffers, id)) {
				makeFramebuffer(*made);
			}
		});
		return handle;
	}

	bool OpenGLRHI::makeFramebuffer(GLFramebuffer& framebuffer)
	{
		const FramebufferDesc& desc = framebuffer.desc;
		GLuint fbo = 0;
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);

		// COLOR attachments
		std::vector<GLenum> drawBuffers;
		drawBuffers.reserve(desc.colorAttachments.size());

		RhiLog::check(desc.colorAttachments.size() <= GL_MAX_COLOR_ATTACHMENTS,"Too many color attachments");

		for (uint32_t i = 0; i < desc.colorAttachments.size(); ++i) {
			const auto& att = desc.colorAttachments[i];
			const GLTexture* tex = getLive(textures, att.texture.id);
			if (!tex) {
				RhiLog::fatal("Failed to create framebuffer object!");
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				glDeleteFramebuffers(1, &fbo);
				return false;
			}

			GLenum attachment = GL_COLOR_ATTACHMENT0 + i;
			drawBuffers.push_back(attachment);

			switch (tex->desc.dimension) {
				case TextureDimension::Tex2D:
					glFramebufferTexture2D(GL_FRAMEBUFFER, attachment,
						tex->desc.sampleCount > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D,
						tex->id, static_cast<GLint>(att.mipLevel));
					break;
				case TextureDimension::Array:
				case TextureDimension::Tex3D:
					// Arrays used to fall through to nothing here: the attachment was silently
					// skipped, the framebuffer came out incomplete and creation failed. The depth
					// path below always handled them; colour targets get the same treatment.
					if (att.layer == UINT32_MAX) {
						glFramebufferTexture(GL_FRAMEBUFFER, attachment, tex->id, static_cast<GLint>(att.mipLevel));
					}
					else {
						glFramebufferTextureLayer(GL_FRAMEBUFFER, attachment, tex->id,
							static_cast<GLint>(att.mipLevel), static_cast<GLint>(att.layer));
					}
					break;
				default:;
			}
		}

		if (!drawBuffers.empty()) {
			glDrawBuffers(static_cast<GLsizei>(drawBuffers.size()), drawBuffers.data());
		}
		else {
			glDrawBuffer(GL_NONE);
			glReadBuffer(GL_NONE);
		}

		if (desc.depthStencilAttachment.has_value()) {
			const auto& att = *desc.depthStencilAttachment;
			const GLTexture* tex = getLive(textures, att.texture.id);
			if (!tex) {
				RhiLog::fatal("Failed to create framebuffer object!");
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				glDeleteFramebuffers(1, &fbo);
				return false;
			}

			switch (tex->desc.dimension) {
			case TextureDimension::Tex2D:
				glFramebufferTexture2D(GL_FRAMEBUFFER, ToGLAttachmentFormat(tex->desc.format),
					tex->desc.sampleCount > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D,
					tex->id, static_cast<GLint>(att.mipLevel));
				break;
			case TextureDimension::Array:
			case TextureDimension::Tex3D:
				if (att.layer == UINT32_MAX) {
					glFramebufferTexture(GL_FRAMEBUFFER,
						ToGLAttachmentFormat(tex->desc.format),
						tex->id,
						static_cast<GLint>(att.mipLevel));
				}
				else {
					glFramebufferTextureLayer(GL_FRAMEBUFFER,
						ToGLAttachmentFormat(tex->desc.format),
						tex->id,
						static_cast<GLint>(att.mipLevel),
						static_cast<GLint>(att.layer));
				}
				break;
			default:;
			}
		}

		if (const GLenum fbStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER); fbStatus != GL_FRAMEBUFFER_COMPLETE) {
			// What it was given, to tell which one (TextureFormat's value, size, samples, level, layer).
			std::string given;
			const auto describe = [&](const char* what, const FramebufferAttachmentDesc& att) {
				const GLTexture* tex = getLive(textures, att.texture.id);
				char line[160];
				std::snprintf(line, sizeof(line), " %s: format %d %ux%ux%u samples %u level %u layer %d;", what,
					tex ? static_cast<int>(tex->desc.format) : -1, tex ? tex->desc.width : 0u, tex ? tex->desc.height : 0u,
					tex ? tex->desc.arrayLayers : 0u, tex ? tex->desc.sampleCount : 0u, att.mipLevel,
					att.layer == UINT32_MAX ? -1 : static_cast<int>(att.layer));
				given += line;
			};
			for (const auto& att : desc.colorAttachments) {
				describe("colour", att);
			}
			if (desc.depthStencilAttachment.has_value()) {
				describe("depth", *desc.depthStencilAttachment);
			}
			RhiLog::fatal("Failed to create framebuffer object! status=0x%x, %ux%u:%s", fbStatus, desc.width, desc.height, given.c_str());

			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			glDeleteFramebuffers(1, &fbo);
			return false;
		}

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		framebuffer.id = fbo;
		return true;
	}

	void OpenGLRHI::destroyFramebuffer(FramebufferHandle framebuffer)
	{
		onDevice([this, framebuffer] { releaseFramebuffer(framebuffer); });
	}

	void OpenGLRHI::releaseFramebuffer(FramebufferHandle framebuffer)
	{
		SFE_GL_CONTEXT_HERE("destroyFramebuffer");
		GLFramebuffer* fb = getLive(framebuffers, framebuffer.id);
		if (!fb) {
			return;
		}
		if (m_prevFramebuffer == fb->id) {
			m_prevFramebuffer = 0;
		}
		if (fb->id != 0) {
			glDeleteFramebuffers(1, &fb->id);
		}
		framebuffers.recycle(framebuffer.id);
	}

	uint64_t OpenGLRHI::getNativeTextureId(TextureHandle tex) const
	{
		const GLTexture* t = getLive(textures, tex.id);
		return t ? t->id : 0;
	}

	namespace {
		// An upload chunk's GL buffer (OpenGLRHI::makeUploadChunk).
		GLuint chunkBuffer(const UploadArena::Slice& slice) {
			return static_cast<GLuint>(reinterpret_cast<uintptr_t>(slice.native));
		}

		// `call` given the texels of `slice` as GL takes them from the unpack buffer: an offset where a pointer goes. The
		// buffer is bound around that call alone, as every other pointer GL is given (nullptr: none) is the CPU's.
		template <typename Call>
		void fromUploadSlice(const UploadArena::Slice& slice, Call&& call) {
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, chunkBuffer(slice));
			call(reinterpret_cast<const void*>(static_cast<uintptr_t>(slice.offset)));
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		}
	}

	void OpenGLRHI::updateTexture(
		TextureHandle tex,
		uint32_t x, uint32_t y,
		uint32_t w, uint32_t h,
		TextureFormat fmt,
		const void* data,
		uint32_t mip,
		uint32_t layer)
	{
		const GLTexture* t = getLive(textures, tex.id);
		if (!data || !t) {
			return;
		}
		// Blocks in the texture's own format, texels in the one given.
		const auto texels = stage(data, static_cast<size_t>(imageBytes(isBlockCompressed(t->desc.format) ? t->desc.format : fmt, w, h)),
			"updateTexture");
		if (!texels) {
			return;
		}
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("updateTexture");
			drainAsked();
			writeTexture(tex, x, y, w, h, fmt, texels, mip, layer);
			return;
		}
		m_mailbox.post([=, this] { writeTexture(tex, x, y, w, h, fmt, texels, mip, layer); });
	}

	void OpenGLRHI::writeTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt,
		const UploadArena::Slice& texels, uint32_t mip, uint32_t layer)
	{
		const GLTexture* t = getLive(textures, tex.id);
		if (!t || t->id == 0) {
			giveBack(texels);
			return;
		}
		const GLenum target = ToOpenglTargetType(t->desc.dimension);
		glBindTexture(target, t->id);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		fromUploadSlice(texels, [&](const void* data) {
			if (isBlockCompressed(t->desc.format)) {
				const GLenum internal = static_cast<GLenum>(ToGLInternalFormat(t->desc.format));
				const auto bytes = static_cast<GLsizei>(texels.size);
				if (t->desc.dimension == TextureDimension::Array) {
					glCompressedTexSubImage3D(target, static_cast<GLint>(mip), x, y, static_cast<GLint>(layer), w, h, 1, internal, bytes, data);
				}
				else {
					glCompressedTexSubImage2D(target, static_cast<GLint>(mip), x, y, w, h, internal, bytes, data);
				}
			}
			else if (t->desc.dimension == TextureDimension::Array) {
				glTexSubImage3D(target, static_cast<GLint>(mip), x, y, static_cast<GLint>(layer), w, h, 1, ToGLFormat(fmt), ToGLType(fmt), data);
			}
			else {
				glTexSubImage2D(target, static_cast<GLint>(mip), x, y, w, h, ToGLFormat(fmt), ToGLType(fmt), data);
			}
		});
		giveBack(texels);
	}

	void OpenGLRHI::updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data)
	{
		const GLTexture* t = getLive(textures, tex.id);
		if (!data || !t || t->desc.dimension != TextureDimension::Cube || face > 5) {
			return;
		}
		const uint32_t w = (std::max)(1u, t->desc.width >> mip);
		const uint32_t h = (std::max)(1u, t->desc.height >> mip);
		const auto texels = stage(data, static_cast<size_t>(imageBytes(t->desc.format, w, h)), "updateCubeFace");
		if (!texels) {
			return;
		}
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("updateCubeFace");
			drainAsked();
			writeCubeFace(tex, face, mip, texels);
			return;
		}
		m_mailbox.post([=, this] { writeCubeFace(tex, face, mip, texels); });
	}

	void OpenGLRHI::writeCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const UploadArena::Slice& texels)
	{
		const GLTexture* t = getLive(textures, tex.id);
		if (!t || t->id == 0) {
			giveBack(texels);
			return;
		}
		const auto w = static_cast<GLsizei>((std::max)(1u, t->desc.width >> mip));
		const auto h = static_cast<GLsizei>((std::max)(1u, t->desc.height >> mip));
		glBindTexture(GL_TEXTURE_CUBE_MAP, t->id);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		fromUploadSlice(texels, [&](const void* data) {
			glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + static_cast<GLint>(face), static_cast<GLint>(mip), 0, 0, w, h,
				ToGLFormat(t->desc.format), ToGLType(t->desc.format), data);
		});
		giveBack(texels);
	}


	ShaderModuleHandle OpenGLRHI::createShaderModule(const ShaderModuleDesc& desc)
	{
		if (toGLShaderStage(desc.stage) == 0) {
			RhiLog::fatal("OpenGLRHI: Unsupported shader stage");
			return {};
		}
		GLShaderModule module{};
		module.desc = desc;
		// On the thread that asks: no GL in it.
		reflectModule(module);
		ShaderModuleHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createShaderModule");
			drainAsked();
			if (!makeShaderModule(module)) {
				return {};
			}
			handle.id = m_shaders.store(std::move(module));
			return handle;
		}
		handle.id = m_shaders.store(std::move(module));
		m_mailbox.post([this, id = handle.id] {
			if (GLShaderModule* made = getLive(m_shaders, id)) {
				makeShaderModule(*made);
			}
		});
		return handle;
	}

	bool OpenGLRHI::makeShaderModule(GLShaderModule& module)
	{
		const ShaderModuleDesc& desc = module.desc;
		GLuint shader = glCreateShader(toGLShaderStage(desc.stage));
		if (shader == 0) {
			RhiLog::fatal("OpenGLRHI: glCreateShader failed");
			return false;
		}

		if (module.driverText.empty()) {
			RhiLog::fatal("OpenGLRHI: Shader '%s' could not be written for the driver (see above)", desc.name.c_str());
			glDeleteShader(shader);
			return false;
		}
		const char* src = module.driverText.c_str();
		glShaderSource(shader, 1, &src, nullptr);
		glCompileShader(shader);

		GLint success = 0;
		glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
		if (!success)
		{
			GLint logLength = 0;
			glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);

			std::string log;
			log.resize(logLength);
			glGetShaderInfoLog(shader, logLength, nullptr, log.data());

			RhiLog::fatal("OpenGLRHI: Shader '%s' compilation failed:\n%s",
				desc.name.c_str(),
				log.c_str()
			);

			glDeleteShader(shader);
			return false;
		}
		module.id = shader;
		module.desc.source = {};
		module.driverText = {};
		return true;
	}

	void OpenGLRHI::destroyShaderModule(ShaderModuleHandle handle)
	{
		onDevice([this, handle] { releaseShaderModule(handle); });
	}

	void OpenGLRHI::releaseShaderModule(ShaderModuleHandle handle)
	{
		SFE_GL_CONTEXT_HERE("destroyShaderModule");
		GLShaderModule* mod = getLive(m_shaders, handle.id);
		if (!mod) {
			return;
		}

		if (mod->id != 0) {
			glDeleteShader(mod->id);
		}
		m_shaders.recycle(handle.id);
	}

	namespace {
		// One level of a texture zero in every layer, as a texture is where nothing was given on every backend.
		void zeroTextureLevel(const GLuint tex, const TextureDesc& desc, const uint32_t mip) {
			if (!isBlockCompressed(desc.format)) {
				glClearTexImage(tex, static_cast<GLint>(mip), ToGLFormat(desc.format), ToGLType(desc.format), nullptr);
				return;
			}
			// A block compressed image cannot be cleared: zero blocks written.
			const uint32_t w = (std::max)(1u, desc.width >> mip);
			const uint32_t h = (std::max)(1u, desc.height >> mip);
			const uint32_t layers = desc.dimension == TextureDimension::Cube ? 6u
				: desc.dimension == TextureDimension::Array ? (std::max)(1u, desc.depth) : 1u;
			const auto bytes = static_cast<size_t>(imageBytes(desc.format, w, h));
			const std::vector<uint8_t> zeros(bytes * layers, 0);
			const auto internal = static_cast<GLenum>(ToGLInternalFormat(desc.format));
			if (desc.dimension == TextureDimension::Tex2D) {
				glCompressedTextureSubImage2D(tex, static_cast<GLint>(mip), 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), internal,
					static_cast<GLsizei>(bytes), zeros.data());
			}
			else {
				glCompressedTextureSubImage3D(tex, static_cast<GLint>(mip), 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h),
					static_cast<GLsizei>(layers), internal, static_cast<GLsizei>(zeros.size()), zeros.data());
			}
		}
	}

	TextureHandle OpenGLRHI::createTexture(const TextureDesc& asked, const void* given)
	{
		// The levels every backend makes (madeMipLevels): a volume asked for a chain had levels past the first left empty,
		// and was sampled as incomplete.
		TextureDesc desc = asked;
		desc.mipLevels = madeMipLevels(asked);
		// The texels every backend takes (takesTexelsAtCreation): an array's were taken here alone. A 2D texture's first
		// level or a volume's slices.
		UploadArena::Slice texels;
		if (takesTexelsAtCreation(desc, given)) {
			const uint64_t slices = desc.dimension == TextureDimension::Tex3D ? (std::max)(1u, desc.depth) : 1u;
			texels = stage(given, static_cast<size_t>(imageBytes(desc.format, desc.width, desc.height) * slices), "createTexture");
			if (!texels) {
				return {};
			}
		}
		GLTexture texture{};
		texture.desc = desc;
		trackTextureMemory(texture.desc, true);
		TextureHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createTexture");
			drainAsked();
			makeTexture(texture, texels);
			handle.id = textures.store(std::move(texture));
			return handle;
		}
		handle.id = textures.store(std::move(texture));
		m_mailbox.post([this, id = handle.id, texels] {
			if (GLTexture* made = getLive(textures, id)) {
				makeTexture(*made, texels);
			}
			else {
				giveBack(texels);
			}
		});
		return handle;
	}

	void OpenGLRHI::makeTexture(GLTexture& texture, const UploadArena::Slice& texels)
	{
		const TextureDesc& desc = texture.desc;
		const bool given = static_cast<bool>(texels);
		GLuint tex;

		const bool msaa = desc.sampleCount > 1 && desc.dimension == TextureDimension::Tex2D;
		auto target = msaa ? GL_TEXTURE_2D_MULTISAMPLE : ToOpenglTargetType(desc.dimension);

		glGenTextures(1, &tex);
		glBindTexture(target, tex);

		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);

		if (msaa) {
			glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE,
				static_cast<GLsizei>(desc.sampleCount),
				ToGLInternalFormat(desc.format),
				static_cast<GLsizei>(desc.width),
				static_cast<GLsizei>(desc.height),
				GL_TRUE);
		}
		else if (desc.dimension == TextureDimension::Tex2D && isBlockCompressed(desc.format)) {
			// Every level made at once; updateTexture writes them as blocks.
			glTexStorage2D(target, static_cast<GLsizei>((std::max)(1u, desc.mipLevels)), static_cast<GLenum>(ToGLInternalFormat(desc.format)),
				static_cast<GLsizei>(desc.width), static_cast<GLsizei>(desc.height));
			if (given) {
				fromUploadSlice(texels, [&](const void* data) {
					glCompressedTexSubImage2D(target, 0, 0, 0, static_cast<GLsizei>(desc.width), static_cast<GLsizei>(desc.height),
						static_cast<GLenum>(ToGLInternalFormat(desc.format)), static_cast<GLsizei>(texels.size), data);
				});
			}
		}
		else if (desc.dimension == TextureDimension::Tex2D) {
			const auto level0 = [&](const void* data) {
				glTexImage2D(target, 0, ToGLInternalFormat(desc.format), static_cast<GLsizei>(desc.width), static_cast<GLsizei>(desc.height), 0,
					ToGLFormat(desc.format), ToGLType(desc.format), data);
			};
			if (given) {
				fromUploadSlice(texels, level0);
			}
			else {
				level0(nullptr);
			}
			// Every level made: built from the texels where the format allows (buildsMipChain), zero otherwise (below). An
			// integer texture given texels had its first level alone, and was sampled as incomplete.
			for (uint32_t mip = 1; mip < desc.mipLevels; ++mip) {
				const GLsizei mw = static_cast<GLsizei>((std::max)(1u, desc.width >> mip));
				const GLsizei mh = static_cast<GLsizei>((std::max)(1u, desc.height >> mip));
				glTexImage2D(target, static_cast<GLint>(mip), ToGLInternalFormat(desc.format), mw, mh, 0,
					ToGLFormat(desc.format), ToGLType(desc.format), nullptr);
			}
			if (given && desc.mipLevels > 1 && buildsMipChain(desc.format)) {
				glGenerateMipmap(target);
			}
		}
		else if (desc.dimension == TextureDimension::Cube) {
			const int levels = desc.mipLevels > 0 ? static_cast<int>(desc.mipLevels) : 1;
			for (int mip = 0; mip < levels; ++mip) {
				const auto w = static_cast<GLsizei>((std::max)(1u, desc.width >> mip));
				const auto h = static_cast<GLsizei>((std::max)(1u, desc.height >> mip));
				for (int face = 0; face < 6; ++face) {
					glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, mip, ToGLInternalFormat(desc.format), w, h, 0,
						ToGLFormat(desc.format), ToGLType(desc.format), nullptr);
				}
			}
		}
		else if (desc.dimension == TextureDimension::Array) {
			// As many layers as every backend makes: its depth.
			const GLsizei layers = static_cast<GLsizei>((std::max)(1u, desc.depth));
			const GLsizei levels = desc.mipLevels > 0 ? static_cast<GLsizei>(desc.mipLevels) : 1;
			glTexStorage3D(target, levels, static_cast<GLenum>(ToGLInternalFormat(desc.format)),
				static_cast<GLsizei>(desc.width),
				static_cast<GLsizei>(desc.height),
				layers);
		}
		else {
			const auto slices = [&](const void* data) {
				glTexImage3D(target, 0, ToGLInternalFormat(desc.format), static_cast<GLsizei>(desc.width), static_cast<GLsizei>(desc.height),
					static_cast<GLsizei>(desc.depth), 0, ToGLFormat(desc.format), ToGLType(desc.format), data);
			};
			if (given) {
				fromUploadSlice(texels, slices);
			}
			else {
				slices(nullptr);
			}
		}

		// Zero where nothing was given, as on every backend: every level without texels, the levels past the first where
		// they are not built from them. glTexImage leaves them undefined. A block compressed texture made without texels has
		// each level written by its caller (createTextureLevels).
		if (!msaa && (given || !isBlockCompressed(desc.format))) {
			const bool built = given && desc.dimension == TextureDimension::Tex2D && buildsMipChain(desc.format);
			for (uint32_t mip = given ? 1u : 0u; !built && mip < desc.mipLevels; ++mip) {
				zeroTextureLevel(tex, desc, mip);
			}
		}

		if (!msaa && (desc.format == TextureFormat::DEPTH24_STENCIL8 || desc.format == TextureFormat::DEPTH32F_STENCIL8))
		{
			glTextureParameteri(tex, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
		}

		if (!msaa) {
			GLint maxLevel = desc.mipLevels > 1 ? static_cast<GLint>(desc.mipLevels - 1) : 0;
			const bool colorMap = given && desc.dimension == TextureDimension::Tex2D;
			glTexParameteri(target, GL_TEXTURE_BASE_LEVEL, 0);
			glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, maxLevel);
			glTexParameteri(target, GL_TEXTURE_MIN_FILTER, maxLevel > 0 ? GL_LINEAR_MIPMAP_LINEAR : (colorMap ? GL_LINEAR : GL_NEAREST));
			glTexParameteri(target, GL_TEXTURE_MAG_FILTER, colorMap ? GL_LINEAR : GL_NEAREST);
			glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(target, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
		}
		if (desc.swizzle == TextureSwizzle::Grey) {
			const GLint grey[] = { GL_RED, GL_RED, GL_RED, GL_ONE };
			glTexParameteriv(target, GL_TEXTURE_SWIZZLE_RGBA, grey);
		}

		glBindTexture(target, 0);
		texture.id = tex;
		giveBack(texels);
	}

	void OpenGLRHI::destroyTexture(TextureHandle texture)
	{
		onDevice([this, texture] { releaseTexture(texture); });
	}

	void OpenGLRHI::releaseTexture(TextureHandle texture)
	{
		SFE_GL_CONTEXT_HERE("destroyTexture");
		GLTexture* t = getLive(textures, texture.id);
		if (!t) {
			return;
		}
		if (t->id != 0) {
			glDeleteTextures(1, &t->id);
		}
		trackTextureMemory(t->desc, false);
		textures.recycle(texture.id);
		// The slot comes back as the next texture made, the picture of another size among them: present puts that one
		// on its read framebuffer, not the one deleted here and still held by it.
		if (texture.id == m_presentReadTexId) {
			m_presentReadTexId = UINT32_MAX;
		}
	}

	// The names traded: a set binds by the handle, looked up as it is applied (applySet), so nothing more holds them.
	void OpenGLRHI::exchangeTextures(TextureHandle texture, TextureHandle other)
	{
		onDevice([this, texture, other] {
			GLTexture* a = getLive(textures, texture.id);
			GLTexture* b = getLive(textures, other.id);
			if (!a || !b || a == b) {
				return;
			}
			std::swap(a->id, b->id);
			std::swap(a->desc, b->desc);
			// The present's read framebuffer is made again for whichever it reads.
			if (texture.id == m_presentReadTexId || other.id == m_presentReadTexId) {
				m_presentReadTexId = UINT32_MAX;
			}
		});
	}

	SamplerHandle OpenGLRHI::createSampler(const SamplerDesc& desc)
	{
		GLSampler sampler{};
		sampler.desc = desc;
		SamplerHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createSampler");
			drainAsked();
			if (!makeSampler(sampler)) {
				return {};
			}
			handle.id = samplers.store(std::move(sampler));
			return handle;
		}
		handle.id = samplers.store(std::move(sampler));
		m_mailbox.post([this, id = handle.id] {
			if (GLSampler* made = getLive(samplers, id)) {
				makeSampler(*made);
			}
		});
		return handle;
	}

	bool OpenGLRHI::makeSampler(GLSampler& sampler)
	{
		const SamplerDesc& desc = sampler.desc;
		GLuint samplerId;
		glGenSamplers(1, &samplerId);
		if (samplerId == 0) {
			return false;
		}

		// By the filter's three parts (filterLinear, filterMips, filterMipLinear); magnification by its within-level one.
		auto toGlFilter = [](FilterMode f, bool isMin) -> GLint
		{
			const bool linear = filterLinear(f);
			if (!isMin || !filterMips(f)) {
				return linear ? GL_LINEAR : GL_NEAREST;
			}
			if (filterMipLinear(f)) {
				return linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
			}
			return linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
		};

		auto toGlAddress = [](AddressMode m) -> GLint
		{
			switch (m) {
			case AddressMode::Repeat:				return GL_REPEAT;
			case AddressMode::ClampToEdge:			return GL_CLAMP_TO_EDGE;
			case AddressMode::MirrorRepeat:			return GL_MIRRORED_REPEAT;
			case AddressMode::ClampToBorder:		return GL_CLAMP_TO_BORDER;
			case AddressMode::MirrorClampToEdge:	return GL_MIRROR_CLAMP_TO_EDGE;
			default:								return GL_CLAMP_TO_EDGE;
			}
		};


	
					/*{BASE_LEVEL, baseLevel},

					{MAX_LEVEL, maxLevel},

					{SWIZZLE_R, static_cast<int>(swizzle.R)},
					{SWIZZLE_G, static_cast<int>(swizzle.G)},
					{SWIZZLE_B, static_cast<int>(swizzle.B)},
					{SWIZZLE_A, static_cast<int>(swizzle.A)},*/


		// filtering
		glSamplerParameteri(samplerId, GL_TEXTURE_MIN_FILTER, toGlFilter(desc.minFilter, true));
		glSamplerParameteri(samplerId, GL_TEXTURE_MAG_FILTER, toGlFilter(desc.magFilter, false));

		// addressing
		glSamplerParameteri(samplerId, GL_TEXTURE_WRAP_S, toGlAddress(desc.addressU));
		glSamplerParameteri(samplerId, GL_TEXTURE_WRAP_T, toGlAddress(desc.addressV));
		glSamplerParameteri(samplerId, GL_TEXTURE_WRAP_R, toGlAddress(desc.addressW));

		if (desc.maxAnisotropy > 1.f) {
			GLfloat cap = 1.f;
			glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &cap);
			float aniso = desc.maxAnisotropy;
			if (aniso > cap) {
				aniso = cap;
			}
			glSamplerParameterf(samplerId, GL_TEXTURE_MAX_ANISOTROPY, aniso);
		}

		// comparison
		if (desc.compareOp == CompareOp::None) {
			glSamplerParameteri(samplerId, GL_TEXTURE_COMPARE_MODE, GL_NONE);
		}
		else {
			glSamplerParameteri(samplerId, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
			glSamplerParameteri(samplerId, GL_TEXTURE_COMPARE_FUNC, ToGLCompareFunc(desc.compareOp));
		}

		// What ClampToBorder reads, as every backend: GL's own default is transparent black.
		const float border[4] = {
			desc.borderColor == BorderColor::OpaqueWhite ? 1.f : 0.f,
			desc.borderColor == BorderColor::OpaqueWhite ? 1.f : 0.f,
			desc.borderColor == BorderColor::OpaqueWhite ? 1.f : 0.f,
			desc.borderColor == BorderColor::TransparentBlack ? 0.f : 1.f,
		};
		glSamplerParameterfv(samplerId, GL_TEXTURE_BORDER_COLOR, border);
		sampler.id = samplerId;
		return true;
	}

	void OpenGLRHI::destroySampler(SamplerHandle sampler)
	{
		onDevice([this, sampler] { releaseSampler(sampler); });
	}

	void OpenGLRHI::releaseSampler(SamplerHandle sampler)
	{
		SFE_GL_CONTEXT_HERE("destroySampler");
		GLSampler* s = getLive(samplers, sampler.id);
		if (!s) {
			return;
		}
		if (s->id != 0) {
			glDeleteSamplers(1, &s->id);
		}
		samplers.recycle(sampler.id);
	}
	static GLbitfield ToGLMask(BlitMask mask)
	{
		GLbitfield bits = 0;
		if (static_cast<uint32_t>(mask) & static_cast<uint32_t>(BlitMask::Color))
			bits |= GL_COLOR_BUFFER_BIT;
		if (static_cast<uint32_t>(mask) & static_cast<uint32_t>(BlitMask::Depth))
			bits |= GL_DEPTH_BUFFER_BIT;
		if (static_cast<uint32_t>(mask) & static_cast<uint32_t>(BlitMask::Stencil))
			bits |= GL_STENCIL_BUFFER_BIT;
		return bits;
	}

	static GLenum ToGLFilter(BlitFilter f)
	{
		switch (f) {
		case BlitFilter::Linear:  return GL_LINEAR;
		case BlitFilter::Nearest:
		default:                  return GL_NEAREST;
		}
	}

	void OpenGLRHI::cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter)
	{
		GLCommandList* list = recordingList(cmd);
		if (!list) {
			return;
		}
		const GLFramebuffer* srcFb = getLive(framebuffers, src.id);
		if (!srcFb || (dst && !getLive(framebuffers, dst.id))) {
			RhiLog::error("OpenGLRHI: cmdBlit refused: the %s framebuffer is not live", srcFb ? "destination" : "source");
			return;
		}
		if (!dst) {
			// What present() puts on the window, as every backend takes a blit into nothing.
			if ((mask & BlitMask::Color) && !srcFb->desc.colorAttachments.empty()) {
				setPresentBlitSource(srcFb->desc.colorAttachments[0].texture, {});
			}
			return;
		}
		list->commands.emplace_back(CmdBlit{ src, dst, mask, filter });
	}

	void OpenGLRHI::cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdSetScissor{ x, y, width, height });
		}
	}

	void OpenGLRHI::cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdSetDepthBias{ constant, slope, clamp });
		}
	}

	void OpenGLRHI::execSetDepthBias(float constant, float slope, float clamp)
	{
		glPolygonOffsetClamp(slope, constant, clamp);
	}

	void OpenGLRHI::execSetScissor(int32_t x, int32_t y, uint32_t width, uint32_t height)
	{
		if (width == 0 || height == 0) {
			glEnable(GL_SCISSOR_TEST);
			glScissor(0, 0, 0, 0);
			return;
		}
		const int fbH = m_currentPassHeight > 0 ? m_currentPassHeight : 1;
		int glX = x;
		int glY = fbH - y - static_cast<int>(height);
		int glW = static_cast<int>(width);
		int glH = static_cast<int>(height);
		if (glX < 0) {
			glW += glX;
			glX = 0;
		}
		if (glY < 0) {
			glH += glY;
			glY = 0;
		}
		if (glW < 0) {
			glW = 0;
		}
		if (glH < 0) {
			glH = 0;
		}
		glEnable(GL_SCISSOR_TEST);
		glScissor(glX, glY, glW, glH);
	}

	void OpenGLRHI::execBlit(FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter)
	{
		if (m_passActive) {
			// A copy between framebuffers is a transfer, outside any pass, on every backend.
			RhiLog::error("OpenGLRHI: cmdBlit inside a render pass; refused");
			return;
		}
		auto resolveFb = [this](FramebufferHandle handle, int& w, int& h) -> GLuint {
			const auto* fb = getLive(framebuffers, handle.id);
			if (!fb) {
				w = 0;
				h = 0;
				return 0;
			}
			w = static_cast<int>(fb->desc.width);
			h = static_cast<int>(fb->desc.height);
			return fb->id;
		};

		int srcW = 0, srcH = 0, dstW = 0, dstH = 0;
		const GLuint srcId = resolveFb(src, srcW, srcH);
		const GLuint dstId = resolveFb(dst, dstW, dstH);
		if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
			return;
		}
		glDisable(GL_SCISSOR_TEST);

		const GLFramebuffer* srcFb = getLive(framebuffers, src.id);
		const GLFramebuffer* dstFb = getLive(framebuffers, dst.id);
		if (!srcFb || !dstFb) {
			return;
		}

		// One attachment into another by the rule every backend keeps (blitKind), each at the level and layer its
		// framebuffer has it attached at. A blit reads the read buffer into every draw buffer: one of each at a time.
		const auto kindOf = [&](const FramebufferAttachmentDesc& from, const FramebufferAttachmentDesc& to, const bool depth) {
			const GLTexture* s = getLive(textures, from.texture.id);
			const GLTexture* d = getLive(textures, to.texture.id);
			return s && d ? blitKind(s->desc, static_cast<uint32_t>(srcW), static_cast<uint32_t>(srcH), d->desc, static_cast<uint32_t>(dstW),
				static_cast<uint32_t>(dstH), depth) : BlitKind::Refused;
		};
		if (mask & BlitMask::Color) {
			const size_t count = (std::min)(srcFb->desc.colorAttachments.size(), dstFb->desc.colorAttachments.size());
			for (size_t i = 0; i < count; ++i) {
				const BlitKind kind = kindOf(srcFb->desc.colorAttachments[i], dstFb->desc.colorAttachments[i], false);
				if (kind == BlitKind::Refused) {
					continue;
				}
				const auto attachment = static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i);
				glNamedFramebufferReadBuffer(srcId, attachment);
				glNamedFramebufferDrawBuffer(dstId, attachment);
				glBlitNamedFramebuffer(srcId, dstId, 0, 0, srcW, srcH, 0, 0, dstW, dstH, GL_COLOR_BUFFER_BIT,
					kind == BlitKind::Scale ? ToGLFilter(filter) : GL_NEAREST);
			}
			if (count > 0) {
				// As createFramebuffer left them.
				std::vector<GLenum> drawBuffers(dstFb->desc.colorAttachments.size());
				for (size_t i = 0; i < drawBuffers.size(); ++i) {
					drawBuffers[i] = static_cast<GLenum>(GL_COLOR_ATTACHMENT0 + i);
				}
				glNamedFramebufferDrawBuffers(dstId, static_cast<GLsizei>(drawBuffers.size()), drawBuffers.data());
				glNamedFramebufferReadBuffer(srcId, GL_COLOR_ATTACHMENT0);
			}
		}
		if (((mask & BlitMask::Depth) || (mask & BlitMask::Stencil)) && srcFb->desc.depthStencilAttachment && dstFb->desc.depthStencilAttachment) {
			const BlitKind kind = kindOf(*srcFb->desc.depthStencilAttachment, *dstFb->desc.depthStencilAttachment, true);
			const GLTexture* s = getLive(textures, srcFb->desc.depthStencilAttachment->texture.id);
			if (kind != BlitKind::Refused && s) {
				// A copy carries the stencil with the depth; a scaled depth is the depth alone, by Nearest.
				const GLbitfield bits = GL_DEPTH_BUFFER_BIT | (kind == BlitKind::Copy && hasStencil(s->desc.format) ? GL_STENCIL_BUFFER_BIT : 0u);
				glBlitNamedFramebuffer(srcId, dstId, 0, 0, srcW, srcH, 0, 0, dstW, dstH, bits, GL_NEAREST);
			}
		}
	}

	static GLbitfield ToGLMemoryBarrier(AccessMask access)
	{
		GLbitfield bits = 0;
		if (access & AccessMask::IndirectCommandRead) {
			bits |= GL_COMMAND_BARRIER_BIT;
		}
		if (access & AccessMask::IndexRead) {
			bits |= GL_ELEMENT_ARRAY_BARRIER_BIT;
		}
		if (access & AccessMask::VertexAttributeRead) {
			bits |= GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT;
		}
		if (access & AccessMask::UniformRead) {
			bits |= GL_UNIFORM_BARRIER_BIT;
		}
		if (access & AccessMask::ShaderRead) {
			bits |= GL_TEXTURE_FETCH_BARRIER_BIT
				| GL_SHADER_IMAGE_ACCESS_BARRIER_BIT
				| GL_SHADER_STORAGE_BARRIER_BIT
				| GL_UNIFORM_BARRIER_BIT
				| GL_FRAMEBUFFER_BARRIER_BIT;
		}
		if (access & AccessMask::ShaderWrite) {
			bits |= GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT;
		}
		if ((access & AccessMask::ColorAttachmentRead) || (access & AccessMask::ColorAttachmentWrite)
			|| (access & AccessMask::DepthStencilAttachmentRead) || (access & AccessMask::DepthStencilAttachmentWrite)) {
			bits |= GL_FRAMEBUFFER_BARRIER_BIT;
		}
		if ((access & AccessMask::TransferRead) || (access & AccessMask::TransferWrite)) {
			bits |= GL_TEXTURE_UPDATE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT;
		}
		if ((access & AccessMask::HostRead) || (access & AccessMask::HostWrite)) {
			bits |= GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT;
		}
		return bits;
	}

	void OpenGLRHI::cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier)
	{
		if (GLCommandList* list = recordingList(cmd)) {
			list->commands.emplace_back(CmdPipelineBarrier{ barrier });
		}
	}

	void OpenGLRHI::writeGpuMark(CommandListHandle cmd, const char* label, const bool endsPass)
	{
		if (GLCommandList* list = recordingList(cmd); list && mGpuFrames[0].start) {
			list->commands.emplace_back(CmdGpuMark{ label, endsPass });
		}
	}

	void OpenGLRHI::execPipelineBarrier(const PipelineBarrier& barrier)
	{
		const GLbitfield bits = ToGLMemoryBarrier(barrier.dstAccess);
		if (bits == 0) {
			return;
		}
		glMemoryBarrier(bits);
	}

	BufferHandle OpenGLRHI::createBuffer(const BufferDesc& desc, const void* initialData)
	{
		GLBuffer buffer{};
		buffer.desc = desc;
		buffer.target = toGLBufferTarget(desc.usage);
		BufferHandle handle;
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("createBuffer");
			drainAsked();
			makeBuffer(buffer, initialData, {});
			if (buffer.id == 0) {
				return {};
			}
			trackBufferMemory(buffer.desc, true);
			handle.id = m_buffers.store(std::move(buffer));
			return handle;
		}
		UploadArena::Slice staged;
		if (initialData && desc.size > 0) {
			staged = stage(initialData, desc.size, "createBuffer");
			if (!staged) {
				return {};
			}
		}
		trackBufferMemory(buffer.desc, true);
		handle.id = m_buffers.store(std::move(buffer));
		m_mailbox.post([this, id = handle.id, staged] {
			if (GLBuffer* made = getLive(m_buffers, id)) {
				makeBuffer(*made, nullptr, staged);
			}
			else {
				giveBack(staged);
			}
		});
		return handle;
	}

	void OpenGLRHI::makeBuffer(GLBuffer& glb, const void* initialData, const UploadArena::Slice& staged)
	{
		const BufferDesc& desc = glb.desc;
		glGenBuffers(1, &glb.id);
		if (glb.id == 0) {
			giveBack(staged);
			return;
		}

		glBindBuffer(glb.target, glb.id);
		if (desc.cpuAccess == CpuAccess::Read || desc.cpuAccess == CpuAccess::ReadWrite) {
			// Read back by the CPU: in the host's memory for good, mapped once, as Vulkan's and Direct3D's read-back memory.
			// Made by glBufferData with a DYNAMIC_READ hint it lived in video memory while the GPU wrote it, and each map
			// moved it to the host's in step with drawing (the driver's "pixel transfer is synchronized with 3D rendering"
			// and "copied/moved from VIDEO memory to HOST memory", a pair a frame for each such buffer). What the GPU
			// wrote is the CPU's once the frame that wrote it has finished: its slot comes round (framesInFlight).
			// Written by the CPU straight into its mapping (its first contents, updateBuffer), as Vulkan writes its host
			// memory: what a map reads at once, with no GPU command to wait for.
			constexpr GLbitfield kMapped = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
			glNamedBufferStorage(glb.id, static_cast<GLsizeiptr>(desc.size), nullptr, kMapped | GL_CLIENT_STORAGE_BIT);
			glb.mapped = glMapNamedBufferRange(glb.id, 0, static_cast<GLsizeiptr>(desc.size), kMapped);
			if (glb.mapped) {
				const void* first = staged ? static_cast<const void*>(staged.data) : initialData;
				if (first) {
					std::memcpy(glb.mapped, first, desc.size);
				}
				else {
					std::memset(glb.mapped, 0, desc.size);
				}
			}
			giveBack(staged);
			glBindBuffer(glb.target, 0);
			return;
		}
		GLenum usage = toGLAccessFlags(desc.cpuAccess);
		// One the CPU never maps is written by the GPU alone: its bytes come by a copy from upload memory, or a shader
		// writes it. COPY, never DRAW: told STATIC_DRAW, NVIDIA's driver watched it written by the GPU, said so in the debug
		// output and moved it about (a mesh pool filled by copies included). DYNAMIC where a shader may write it again and
		// again (a storage or indirect buffer), STATIC where only copies fill it.
		if (desc.cpuAccess == CpuAccess::None) {
			usage = (desc.usage & (BufferUsage::Storage | BufferUsage::Indirect)) ? GL_DYNAMIC_COPY : GL_STATIC_COPY;
		}
		glBufferData(glb.target, static_cast<GLsizeiptr>(desc.size), initialData, usage);
		if (staged) {
			// Its contents asked off the device's thread: copied from their upload slice.
			glCopyNamedBufferSubData(chunkBuffer(staged), glb.id, static_cast<GLintptr>(staged.offset), 0, static_cast<GLsizeiptr>(desc.size));
			giveBack(staged);
		}
		else if (!initialData && desc.size > 0) {
			// Without data, zeros (RenderHardwareInterface::createBuffer): glBufferData leaves the store undefined. Cleared by
			// the GPU rather than uploaded from a block of zeros, as a mesh pool is hundreds of MB; a map waits for the clear.
			glClearBufferData(glb.target, GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE, nullptr);
		}
		glBindBuffer(glb.target, 0);
	}

	void OpenGLRHI::destroyBuffer(BufferHandle handle)
	{
		onDevice([this, handle] { releaseBuffer(handle); });
	}

	void OpenGLRHI::releaseBuffer(BufferHandle handle)
	{
		SFE_GL_CONTEXT_HERE("destroyBuffer");
		GLBuffer* glb = getLive(m_buffers, handle.id);
		if (!glb) {
			return;
		}
		if (m_openCommandList) {
			// The open list may already name it, and names are resolved when the list is replayed: the buffer and
			// its id stay until the submit, or a buffer created meanwhile could take the id and be bound instead.
			if (std::find(m_pendingBufferDestroys.begin(), m_pendingBufferDestroys.end(), handle.id) == m_pendingBufferDestroys.end()) {
				m_pendingBufferDestroys.push_back(handle.id);
			}
			return;
		}

		if (glb->writing) {
			giveBack(glb->writing);
			glb->writing = {};
		}
		if (glb->id != 0)
		{
			glDeleteBuffers(1, &glb->id);
		}
		trackBufferMemory(glb->desc, false);
		m_buffers.recycle(handle.id);
	}

	void OpenGLRHI::updateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data)
	{
		if (onDeviceThread()) {
			SFE_GL_CONTEXT_HERE("updateBuffer");
			drainAsked();
			execUpdateBuffer(handle, offset, size, data);
			return;
		}
		const GLBuffer* glb = getLive(m_buffers, handle.id);
		if (!glb || !data || size == 0) {
			return;
		}
		if (offset + size > glb->desc.size) {
			RhiLog::error("OpenGLRHI: updateBuffer past the buffer's end: %zu + %zu of %zu", offset, size, static_cast<size_t>(glb->desc.size));
			return;
		}
		const auto staged = stage(data, size, "updateBuffer");
		if (!staged) {
			return;
		}
		m_mailbox.post([this, handle, offset, staged] {
			const GLBuffer* glb = getLive(m_buffers, handle.id);
			if (glb && glb->mapped) {
				std::memcpy(static_cast<uint8_t*>(glb->mapped) + offset, staged.data, staged.size);
			}
			else if (glb && glb->id != 0) {
				glCopyNamedBufferSubData(chunkBuffer(staged), glb->id, static_cast<GLintptr>(staged.offset), static_cast<GLintptr>(offset),
					static_cast<GLsizeiptr>(staged.size));
			}
			giveBack(staged);
		});
	}

	void OpenGLRHI::cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data)
	{
		if (!recordingList(cmd)) {
			return;
		}
		execUpdateBuffer(handle, offset, size, data);
	}

	void OpenGLRHI::cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst,
		size_t srcOffset, size_t dstOffset, size_t size)
	{
		GLCommandList* list = recordingList(cmd);
		if (!list || size == 0) {
			return;
		}
		const GLBuffer* s = getLive(m_buffers, src.id);
		const GLBuffer* d = getLive(m_buffers, dst.id);
		if (!s || !d) {
			return;
		}
		if (srcOffset + size > s->desc.size || dstOffset + size > d->desc.size) {
			RhiLog::error("OpenGLRHI: cmdCopyBuffer OOB src=%zu dst=%zu size=%zu", srcOffset, dstOffset, size);
			return;
		}
		// Where it is in the list, as on every backend: it was done as it was recorded, before the list's earlier
		// dispatches had run, and took what they were to write before they wrote it.
		list->commands.emplace_back(CmdCopyBuffer{ src, dst, srcOffset, dstOffset, size });
	}

	void OpenGLRHI::execCopyBuffer(const CmdCopyBuffer& copy)
	{
		const GLBuffer* s = getLive(m_buffers, copy.src.id);
		const GLBuffer* d = getLive(m_buffers, copy.dst.id);
		if (!s || !d || s->id == 0 || d->id == 0) {
			return;
		}
		glCopyNamedBufferSubData(s->id, d->id, static_cast<GLintptr>(copy.srcOffset), static_cast<GLintptr>(copy.dstOffset),
			static_cast<GLsizeiptr>(copy.size));
	}

	void OpenGLRHI::cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count)
	{
		GLCommandList* list = recordingList(cmd);
		const auto* s = getLive(textures, src.id);
		const auto* d = getLive(textures, dst.id);
		if (!list || !s || !d) {
			return;
		}
		CmdCopyTexture command{ src, dst, {} };
		for (size_t i = 0; i < count; ++i) {
			if (textureCopyFits(s->desc, d->desc, copies[i])) {
				command.copies.push_back(copies[i]);
			}
		}
		if (!command.copies.empty()) {
			list->commands.emplace_back(std::move(command));
		}
	}

	void OpenGLRHI::execCopyTexture(const CmdCopyTexture& copy)
	{
		const auto* s = getLive(textures, copy.src.id);
		const auto* d = getLive(textures, copy.dst.id);
		if (!s || !d || s->id == 0 || d->id == 0) {
			return;
		}
		// What a dispatch before it wrote into the source as an image.
		glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
		for (const auto& c : copy.copies) {
			glCopyImageSubData(s->id, ToOpenglTargetType(s->desc.dimension), static_cast<GLint>(c.srcLevel), static_cast<GLint>(c.srcX),
				static_cast<GLint>(c.srcY), static_cast<GLint>(c.srcLayer), d->id, ToOpenglTargetType(d->desc.dimension),
				static_cast<GLint>(c.dstLevel), static_cast<GLint>(c.dstX), static_cast<GLint>(c.dstY), static_cast<GLint>(c.dstLayer),
				static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), 1);
		}
	}

	void OpenGLRHI::execUpdateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data)
	{
		GLBuffer* glb = getLive(m_buffers, handle.id);
		if (!glb || glb->id == 0 || data == nullptr || size == 0) {
			return;
		}
		if (glb->mapped) {
			// Read back by the CPU: written into its mapping (makeBuffer).
			if (offset + size <= glb->desc.size) {
				std::memcpy(static_cast<uint8_t*>(glb->mapped) + offset, data, size);
			}
			return;
		}

		glNamedBufferSubData(glb->id,
			static_cast<GLintptr>(offset),
			static_cast<GLsizeiptr>(size),
			data);
	}

	TransientAllocation OpenGLRHI::allocTransient(size_t size)
	{
		if (size == 0) {
			return {};
		}
		if (!getLive(m_buffers, m_transientBuffer.id)) {
			GLint uniformAlign = 0;
			GLint storageAlign = 0;
			glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &uniformAlign);
			glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &storageAlign);
			m_transientAlign = (std::max)({ size_t{ 16 }, static_cast<size_t>(uniformAlign), static_cast<size_t>(storageAlign) });
			size_t capacity = size_t{ 1 } << 20;
			while (capacity < m_transientPeak) {
				capacity *= 2;
			}
			BufferDesc desc;
			desc.size = capacity;
			desc.usage = BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::Vertex | BufferUsage::Index;
			desc.debugName = "Transient";
			desc.always = "what a frame writes for itself goes through it";
			m_transientBuffer = createBuffer(desc, nullptr);
			m_transientCapacity = m_transientBuffer ? capacity : 0;
			m_transientUsed = 0;
		}
		if (!m_uploads) {
			return {};
		}

		const size_t offset = (m_transientUsed + m_transientAlign - 1) & ~(m_transientAlign - 1);
		m_transientPeak = (std::max)(m_transientPeak, offset + size);
		if (offset + size > m_transientCapacity) {
			BufferDesc desc;
			desc.size = size;
			desc.usage = BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::Vertex | BufferUsage::Index;
			desc.debugName = "Transient overflow";
			desc.always = "what a frame writes for itself goes through it";
			auto& overflow = m_transientOverflow.emplace_back();
			overflow.buffer = createBuffer(desc, nullptr);
			overflow.slice = m_uploads->take(size, 16);
			if (!overflow.buffer || !overflow.slice) {
				RhiLog::error("OpenGLRHI: allocTransient: no memory for %zu bytes", size);
				return {};
			}
			return { overflow.buffer, 0, overflow.slice.data };
		}
		// The upload piece laid over [offset, offset + size): the last one where it reaches that far, else a new one laid
		// from here (what the last left over goes unused).
		if (m_transientPieces.empty() || offset + size > m_transientPieces.back().at + m_transientPieces.back().slice.size) {
			const size_t pieceSize = (std::min)((std::max)(size, kTransientPiece), m_transientCapacity - offset);
			TransientPiece piece;
			piece.slice = m_uploads->take(pieceSize, 16);
			piece.at = offset;
			if (!piece.slice) {
				RhiLog::error("OpenGLRHI: allocTransient: no upload memory for %zu bytes", pieceSize);
				return {};
			}
			m_transientPieces.push_back(piece);
		}
		auto& piece = m_transientPieces.back();
		piece.used = offset + size - piece.at;
		m_transientUsed = offset + size;
		return { m_transientBuffer, static_cast<uint32_t>(offset), piece.slice.data + (offset - piece.at) };
	}

	void OpenGLRHI::uploadTransient()
	{
		// Copied on the GPU, after the draws of the lists before that read the same region.
		if (const GLBuffer* transient = getLive(m_buffers, m_transientBuffer.id)) {
			for (const auto& piece : m_transientPieces) {
				glCopyNamedBufferSubData(chunkBuffer(piece.slice), transient->id, static_cast<GLintptr>(piece.slice.offset),
					static_cast<GLintptr>(piece.at), static_cast<GLsizeiptr>(piece.used));
			}
		}
		for (const auto& piece : m_transientPieces) {
			giveBack(piece.slice);
		}
		m_transientPieces.clear();
		for (auto& overflow : m_transientOverflow) {
			if (const GLBuffer* buffer = getLive(m_buffers, overflow.buffer.id); buffer && overflow.slice) {
				glCopyNamedBufferSubData(chunkBuffer(overflow.slice), buffer->id, static_cast<GLintptr>(overflow.slice.offset), 0,
					static_cast<GLsizeiptr>(overflow.slice.size));
			}
			giveBack(overflow.slice);
			overflow.slice = {};
		}
	}

	void OpenGLRHI::resetTransient()
	{
		m_transientUsed = 0;
		for (const auto& overflow : m_transientOverflow) {
			releaseBuffer(overflow.buffer);
		}
		m_transientOverflow.clear();
		if (m_transientBuffer && m_transientPeak > m_transientCapacity) {
			// Too small for the list just replayed: the next allocation makes one sized to the peak.
			releaseBuffer(m_transientBuffer);
			m_transientBuffer = {};
		}
	}

	void* OpenGLRHI::mapBuffer(BufferHandle handle, MapMode mode)
	{
		// The device's thread's, as on every backend (RenderHardwareInterface::mapBuffer): a worker's shared context too.
		if (!onDeviceThread()) {
			RhiLog::error("OpenGLRHI: a buffer mapped off the device's thread");
			return nullptr;
		}
		SFE_GL_CONTEXT_HERE("mapBuffer");
		drainAsked();
		GLBuffer* glb = getLive(m_buffers, handle.id);
		if (!glb || glb->id == 0) {
			return nullptr;
		}
		if (glb->mapped) {
			// Read back by the CPU: mapped for good (makeBuffer), what a finished frame wrote there already.
			return glb->mapped;
		}
		if (mode == MapMode::Write) {
			// By the single-copy rule: the whole buffer written once into upload memory, copied into it on the GPU as it
			// is unmapped (what was there is gone, RenderHardwareInterface::mapBuffer).
			if (glb->writing) {
				RhiLog::error("OpenGLRHI: a buffer mapped for writing twice");
				return nullptr;
			}
			glb->writing = m_uploads ? m_uploads->take(static_cast<size_t>(glb->desc.size), 16) : UploadArena::Slice{};
			if (!glb->writing) {
				RhiLog::error("OpenGLRHI: no upload memory to map %zu bytes for writing", static_cast<size_t>(glb->desc.size));
				return nullptr;
			}
			return glb->writing.data;
		}

		glBindBuffer(glb->target, glb->id);

		GLbitfield flags = toGLMapFlags(mode, glb->desc.cpuAccess);

		void* ptr = glMapBufferRange(
			glb->target,
			0,
			static_cast<GLsizeiptr>(glb->desc.size),
			flags
		);

		// Можно оставить привязанным или отвязать — в зависимости от стиля
		glBindBuffer(glb->target, 0);

		return ptr;
	}

	void OpenGLRHI::unmapBuffer(BufferHandle handle)
	{
		if (!onDeviceThread()) {
			RhiLog::error("OpenGLRHI: a buffer unmapped off the device's thread");
			return;
		}
		SFE_GL_CONTEXT_HERE("unmapBuffer");
		GLBuffer* glb = getLive(m_buffers, handle.id);
		if (!glb || glb->id == 0 || glb->mapped) {
			return;
		}
		if (glb->writing) {
			glCopyNamedBufferSubData(chunkBuffer(glb->writing), glb->id, static_cast<GLintptr>(glb->writing.offset), 0,
				static_cast<GLsizeiptr>(glb->desc.size));
			giveBack(glb->writing);
			glb->writing = {};
			return;
		}

		glBindBuffer(glb->target, glb->id);
		glUnmapBuffer(glb->target);
		glBindBuffer(glb->target, 0);
	}
}
