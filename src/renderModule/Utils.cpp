#include "Utils.h"

#include <algorithm>
#include <cmath>

#include "mathModule/Utils.h"

#include "assetsModule/modelModule/Mesh.h"
#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "mathModule/Quaternion.h"
#include "renderModule/DeviceLife.h"
#include "renderModule/TerrainPatch.h"
#include "systemsModule/SystemManager.h"
#include "windowsModule/Window.h"

using namespace SFE::Render;

void Utils::drawGroundPatch(const CommandListHandle cmd, const Math::Vec4& patch) {
	// The mesh's two triangles in each of the square's cells, row by row, their corners made from their index
	// (g_buffer_ground.vs): six vertices a cell, split as the mesh splits it, so a crease along either diagonal is an edge.
	// The tessellation cuts them by their size on the screen (g_buffer_ground.tesc).
	constexpr uint32_t kMostCells = 1024;
	const float spacing = Render::terrainPatch().grid.z;
	const auto cells = spacing > 1e-4f ? (std::min)(static_cast<uint32_t>(std::lround(patch.z / spacing)), kMostCells) : 0u;
	if (cells == 0) {
		return;
	}
	Engine::instance()->rhi()->cmdDraw(cmd, cells * cells * 6);
}

// A LineStrip batch is never merged with an existing one: appending vertices to a strip joins the
// last vertex of the old run to the first of the new, drawing a segment nobody asked for.
std::vector<SFE::Math::Vec3>& Utils::getVerticesArray(const Math::Vec4& color, float thickness, PrimitiveTopology renderType) {
	auto it = std::find_if(renderVertices.begin(), renderVertices.end(), [color, thickness, renderType](std::pair<LineData, std::vector<Math::Vec3>>& a) {
		return a.first.color == color && std::fabs(a.first.thickness - thickness) <= std::numeric_limits<float>::epsilon() && a.first.renderType == renderType && renderType != PrimitiveTopology::LineStrip;
	});

	if (it != renderVertices.end()) {
		return it->second;
	}

	renderVertices.push_back(std::make_pair(LineData{ color, thickness, renderType }, std::vector<Math::Vec3>()));
	return renderVertices.back().second;
}

std::vector<Utils::Triangle>& Utils::getTrianglesArray(const TriangleData& data) {
	auto it = std::find_if(renderTriangles.begin(), renderTriangles.end(), [&data](std::pair<TriangleData, std::vector<Triangle>>& a) {
		return a.first == data;
	});

	if (it != renderTriangles.end()) {
		return it->second;
	}

	renderTriangles.push_back(std::make_pair(data, std::vector<Triangle>()));
	return renderTriangles.back().second;
}


TransientAllocation Utils::allocMatrices(const std::vector<Math::Mat4>& matrices, size_t count) {
	const auto allocation = Engine::instance()->rhi()->allocTransient(sizeof(Math::Mat4) * count);
	if (!allocation) {
		return allocation;
	}
	auto* out = static_cast<Math::Mat4*>(allocation.data);
	for (size_t i = 0; i < count; ++i) {
		out[i] = matrices.empty() ? Math::Mat4{} : matrices[(std::min)(i, matrices.size() - 1)];
	}
	return allocation;
}

VertexLayoutDesc Utils::quadLayout() {
	VertexLayoutDesc layout;
	layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
	layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex2D, position)), false);
	layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex2D, texCoords)), false);
	return layout;
}

GraphicsPipelineDesc Utils::screenPipeline(std::vector<Held<ShaderModuleHandle>>& shaders, const RenderPassHandle renderPass,
	std::vector<DescriptorSetLayoutHandle> sets, const char* fragment, const char* vertex) {
	auto* rhi = Engine::instance()->rhi();
	GraphicsPipelineDesc desc;
	desc.layout = quadLayout();
	desc.topology = PrimitiveTopology::Triangles;
	desc.cullMode = CullMode::None;
	desc.depthStencilState.depthTest = false;
	desc.depthStencilState.depthWrite = false;
	desc.renderPass = renderPass;
	desc.descriptorSetLayouts = std::move(sets);
	desc.shaders.vertex = keep(shaders, rhi->loadShader(ShaderStage::Vertex, vertex));
	desc.shaders.fragment = keep(shaders, rhi->loadShader(ShaderStage::Fragment, fragment));
	return desc;
}

void Utils::renderQuad(CommandListHandle cmd) {
	// Made as it is first drawn, let go of with the device and made again as it is next drawn.
	static BufferHandle quadVBO;
	static DeviceLife::Membership life("screen quad", DeviceLife::Layer::Assets, [] {
		if (quadVBO) {
			Engine::instance()->rhi()->destroyBuffer(quadVBO);
		}
		quadVBO = {};
	}, [] {});

	if (!quadVBO) {
		const auto mesh = Mesh<Vertex2D>{
			{
				{ {-1.f,  1.f}, {0.f, 1.f} },
				{ {-1.f, -1.f}, {0.f, 0.f} },
				{ { 1.f,  1.f}, {1.f, 1.f} },\

				{ { 1.f, -1.f}, {1.f, 0.f} },
				{ { 1.f,  1.f}, {1.f, 1.f} },
				{ {-1.f, -1.f}, {0.f, 0.f} },
			}
		};

		BufferDesc desc;
		desc.usage = BufferUsage::Vertex;
		desc.size = sizeof(Vertex2D) * mesh.vertices.size();
		desc.cpuAccess = CpuAccess::None;
		desc.debugName = "Screen quad";
		quadVBO = Engine::instance()->rhi()->createBuffer(desc, mesh.vertices.read().data());
	}

	Engine::instance()->rhi()->cmdBindVertexBuffer(cmd, 0, quadVBO);
	Engine::instance()->rhi()->cmdDraw(cmd, 6);
}

void Utils::screenTarget(const char* name, Held<TextureHandle>& texture, Held<FramebufferHandle>& framebuffer, const RenderPassHandle renderPass,
	const TextureFormat format, const int divisor, const bool post, const TextureUsage usage) {
	auto* rhi = Engine::instance()->rhi();
	framebuffer.reset();
	texture.reset();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto w = static_cast<uint32_t>((std::max)(1, (post ? screen.postW : screen.renderW) / divisor));
	const auto h = static_cast<uint32_t>((std::max)(1, (post ? screen.postH : screen.renderH) / divisor));
	TextureDesc desc;
	desc.width = w;
	desc.height = h;
	desc.format = format;
	desc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled | usage;
	desc.debugName = name;
	desc.always = "drawn into every frame";
	texture = own(rhi->createTexture(desc));
	FramebufferDesc fb;
	fb.width = w;
	fb.height = h;
	fb.renderPass = renderPass;
	fb.colorAttachments = { { texture.get() } };
	framebuffer = own(rhi->createFramebuffer(fb));
}

void Utils::renderQuad(CommandListHandle cmd, float x1 = -1.f, float y1 = -1.f, float x2 = 1.f, float y2 = 1.f) {
	Mesh<Vertex3D> mesh{ {
			// positions        // texture Coords
		{{x1, y2, 0.0f}, { 0.0f, 1.0f }},
		{ {x1, y1, 0.0f}, {0.0f, 0.0f} },
		{ {x2, y2, 0.0f}, {1.0f, 1.0f} },
		{ {x2, y1, 0.0f}, {1.0f, 0.0f} },
	} };

	static PipelineHandle pipeline;
	if (!pipeline) {
		GraphicsPipelineDesc pipelineDesc;
		pipelineDesc.topology = PrimitiveTopology::TriangleStrip;
		pipelineDesc.cullMode = CullMode::None;
		pipelineDesc.fillMode = PolygonFillMode::Fill;
		

		pipelineDesc.layout.bindings = {
			{ 0, sizeof(Vertex3D), VertexInputRate::PerVertex }
		};
		pipelineDesc.layout.attributes = {
			{ 0, 0, VertexFormat::Float3, offsetof(Vertex3D, position), false },
			{ 1, 0, VertexFormat::Float2, offsetof(Vertex3D, texCoords), false }
		};

		pipeline = Engine::instance()->rhi()->createGraphicsPipeline(pipelineDesc);
	}

	const auto vbo = Engine::instance()->rhi()->allocTransient(sizeof(Vertex3D) * mesh.vertices.size());
	if (!vbo) {
		return;
	}
	std::memcpy(vbo.data, mesh.vertices.read().data(), sizeof(Vertex3D) * mesh.vertices.size());
	Engine::instance()->rhi()->cmdBindPipeline(cmd, pipeline);
	Engine::instance()->rhi()->cmdBindVertexBuffer(cmd, 0, vbo.buffer, vbo.offset);
	Engine::instance()->rhi()->cmdDraw(cmd, mesh.vertices.size());
}

void Utils::renderLine(const Math::Vec3& begin, const Math::Vec3& end, const Math::Vec4& color, float thickness) {
	getVerticesArray(color, thickness, PrimitiveTopology::Lines).emplace_back(begin);
	getVerticesArray(color, thickness, PrimitiveTopology::Lines).emplace_back(end);
}

void Utils::renderCube(const Math::Vec3& LTN, const Math::Vec3& RBF, const Math::Mat4& rotate, const Math::Vec3& pos, const Math::Vec4& color) {
	//		LTF*------------*RTF
	//		 / |           /|
	//      /  |          / |
	//     /   |         /  |
	// LTN*-----------*RTN  |
	//    |    |        |   |
	//    |    |        |   |
	//    |    *LBF-----|---*RBF
	//    |   /         |  /
	//    |  /          | /
	//    | /           |/
	// LBN*-------------*RBN   


	//Math::Vec3 LTN = { -far,  far, far };
	Math::Vec3 RTN = { RBF.x, LTN.y, LTN.z };
	Math::Vec3 LBN = { LTN.x, RBF.y, LTN.z };
	Math::Vec3 RBN = { RBF.x, RBF.y, LTN.z };

	Math::Vec3 LTF = { LTN.x, LTN.y, RBF.z };
	Math::Vec3 RTF = { RBF.x, LTN.y, RBF.z };
	Math::Vec3 LBF = { LTN.x, RBF.y, RBF.z };
	//Math::Vec3 RBF = { far, -far, -far };
	

	float vertices[] = {
		//far cube
		//backward
		LTN.x, LTN.y, LTN.z, //start
		RTN.x, RTN.y, RTN.z, //end

		LTN.x, LTN.y, LTN.z, //start
		LBN.x, LBN.y, LBN.z, //end

		LBN.x, LBN.y, LBN.z, //start
		RBN.x, RBN.y, RBN.z, //end

		RBN.x, RBN.y, RBN.z, //start
		RTN.x, RTN.y, RTN.z, //end
		//forward
		LTF.x, LTF.y, LTF.z, //start
		RTF.x, RTF.y, RTF.z, //end

		LTF.x, LTF.y, LTF.z, //start
		LBF.x, LBF.y, LBF.z, //end

		LBF.x, LBF.y, LBF.z, //start
		RBF.x, RBF.y, RBF.z, //end

		RBF.x, RBF.y, RBF.z, //start
		RTF.x, RTF.y, RTF.z, //end
		//right
		RTN.x, RTN.y, RTN.z, //start
		RTF.x, RTF.y, RTF.z, //end

		RBN.x, RBN.y, RBN.z, //start
		RBF.x, RBF.y, RBF.z, //end
		//left
		LTN.x, LTN.y, LTN.z, //start
		LTF.x, LTF.y, LTF.z, //end

		LBN.x, LBN.y, LBN.z, //start
		LBF.x, LBF.y, LBF.z, //end
	};

	// Create a rotation matrix (e.g., rotate 45 degrees around the Y-axis)
	const Math::Mat4 transform = Math::translate(Math::Mat4(1.0f), Math::Vec3(pos)) * Math::Mat4(rotate);
	auto& vertArray = getVerticesArray(color, 1.f, PrimitiveTopology::Lines);

	// Apply the rotation to the cube vertices
	for (int i = 0; i < sizeof(vertices) / sizeof(float); i += 3) {
		Math::Vec4 vertex(vertices[i], vertices[i + 1], vertices[i + 2], 1.0f);

		// Apply the model and rotation transformations
		vertex = transform * vertex;
		vertArray.emplace_back(vertex);
	}
}

void Utils::renderQuad(Render::CommandListHandle cmd, const Math::Vec3& min, const Math::Vec3& max, const Math::Mat4& rotate, const Math::Vec3& pos, const Math::Vec4& color) {
	//   A         max
	//    *---------*
	//    |         |
	//    |         |
	//    |         |
	//min *---------* B

	const Math::Vec3 A = { min.x, max.y, min.z };
	const Math::Vec3 B = { max.x, min.y, max.z };

	Triangle vertices[] = {
		{min, A, max, color},
		{min, max, B, color}
	};

	// Create a rotation matrix (e.g., rotate 45 degrees around the Y-axis)
	const Math::Mat4 transform = Math::translate(Math::Mat4(1.0f), Math::Vec3(pos)) * Math::Mat4(rotate);
	auto& vertArray = getTrianglesArray({});

	// Apply the rotation to the cube vertices
	for (int i = 0; i < sizeof(vertices) / sizeof(Triangle); i++) {
		auto& tr = vertices[i];
		tr.A.color = color;
		tr.B.color = color;
		tr.C.color = color;
		// Apply the model and rotation transformations
		tr.A.position = transform * Math::Vec4(tr.A.position, 1.f);
		tr.B.position = transform * Math::Vec4(tr.B.position, 1.f);
		tr.C.position = transform * Math::Vec4(tr.C.position, 1.f);
		vertArray.emplace_back(tr);
	}
}

void Utils::renderCubeMesh(const Math::Vec3& LTN, const Math::Vec3& RBF, const Math::Mat4& rotate, const Math::Vec3& pos, const Math::Vec4& color) {
	//		LTF*------------*RTF
	//		 / |           /|
	//      /  |          / |
	//     /   |         /  |
	// LTN*-----------*RTN  |
	//    |    |        |   |
	//    |    |        |   |
	//    |    *LBF-----|---*RBF
	//    |   /         |  /
	//    |  /          | /
	//    | /           |/
	// LBN*-------------*RBN   


	//Math::Vec3 LTN = { -far,  far, far };
	Math::Vec3 RTN = { RBF.x, LTN.y, LTN.z };
	Math::Vec3 LBN = { LTN.x, RBF.y, LTN.z };
	Math::Vec3 RBN = { RBF.x, RBF.y, LTN.z };

	Math::Vec3 LTF = { LTN.x, LTN.y, RBF.z };
	Math::Vec3 RTF = { RBF.x, LTN.y, RBF.z };
	Math::Vec3 LBF = { LTN.x, RBF.y, RBF.z };
	//Math::Vec3 RBF = { far, -far, -far };


	Triangle vertices[] = {
		{RTN, LTN,  LBN, color},
		{RBN, RTN, LBN, color},

		{LBN, LTN, LBF, color},
		{LBF, LTN, LTF, color},

		{LTF, LTN,  RTN, color},
		{RTF, LTF,   RTN, color},

		{RBF, RTF, RBN, color},
		{RBN, RTF, RTN, color},

		{LTF, RTF, LBF, color},
		{LBF, RTF, RBF, color},

		{LBN, LBF,  RBN, color},
		{LBF, RBF,  RBN, color},
	};

	// Create a rotation matrix (e.g., rotate 45 degrees around the Y-axis)
	const Math::Mat4 transform = Math::translate(Math::Mat4(1.0f), Math::Vec3(pos)) * Math::Mat4(rotate);
	auto& vertArray = getTrianglesArray({false, true, true});

	// Apply the rotation to the cube vertices
	for (int i = 0; i < sizeof(vertices) / sizeof(Triangle); i++) {
		auto& tr = vertices[i];
		tr.A.color = color;
		tr.B.color = color;
		tr.C.color = color;

		// Apply the model and rotation transformations
		tr.A.position = transform * Math::Vec4(tr.A.position, 1.f);
		tr.B.position = transform * Math::Vec4(tr.B.position, 1.f);
		tr.C.position = transform * Math::Vec4(tr.C.position, 1.f);
		vertArray.emplace_back(tr);
	}
}


void Utils::renderCircle(const Math::Vec3& pos, const Math::Quaternion<float>& quat, const Math::Mat4& scale, float radius, const Math::Vec4& color, int numSegments, float lineThicness, PrimitiveTopology renderType) {
	auto& vertArray = getVerticesArray(color, lineThicness, renderType);

	auto transform = Math::translate(Math::Mat4{1.f}, pos)* quat.toMat4() * scale;

	for (int i = 0; i < numSegments; ++i) {
		float theta = 2.0f * Math::pi<float>() * static_cast<float>(i) / static_cast<float>(numSegments);

		float x = radius * std::cos(theta);
		float y = radius * std::sin(theta);
		
		vertArray.push_back(transform * Math::Vec4{ x, y, 0.f, 1.f});
	}
}

void Utils::renderCircleFilled(const Math::Vec3& pos, const Math::Quaternion<float>& quat, const Math::Mat4& scale, float radius, const Math::Vec4& color, int numSegments, float startAngle, float delta) {
	auto& vertArray = getTrianglesArray({});

	auto transform = Math::translate(Math::Mat4{1.f}, pos) * quat.toMat4() * scale;
	for (int i = 0; i < numSegments; i++) {
		Triangle tr;
		tr.A.color = color;
		tr.B.color = color;
		tr.C.color = color;

		float theta = Math::radians(startAngle + delta * static_cast<float>(i) / static_cast<float>(numSegments));
		tr.A.position.x = radius * std::cos(theta);
		tr.A.position.y = radius * std::sin(theta);
		tr.A.position = transform * Math::Vec4{ tr.A.position, 1.f};

		theta = Math::radians(startAngle + delta * static_cast<float>(i + 1) / static_cast<float>(numSegments));
		tr.B.position.x = radius * std::cos(theta);
		tr.B.position.y = radius * std::sin(theta);
		tr.B.position = transform * Math::Vec4{ tr.B.position, 1.f};

		tr.C.position = pos;

		vertArray.push_back(tr);
	}
}

void Utils::renderCone(const Math::Vec3& pos, const Math::Quaternion<float>& quat, const Math::Mat4& scale,	float radius, float height, const Math::Vec4& color, int numSegments) {
	auto& vertArray = getTrianglesArray({});

	auto transform = Math::translate(Math::Mat4{1.f}, pos) * quat.toMat4() * scale;

	for (int i = 0; i < numSegments; i++) {
		Triangle tr;
		tr.A.color = color;
		tr.B.color = color;
		tr.C.color = color;

		float theta = Math::radians(360.f * static_cast<float>(i) / static_cast<float>(numSegments));
		tr.A.position.x = radius * std::cos(theta);
		tr.A.position.z = radius * std::sin(theta);
		tr.A.position = transform * Math::Vec4{ tr.A.position, 1.f};
		
		theta = Math::radians(360.f * static_cast<float>(i + 1) / static_cast<float>(numSegments));
		tr.B.position.x = radius * std::cos(theta);
		tr.B.position.z = radius * std::sin(theta);
		tr.B.position = transform * Math::Vec4{ tr.B.position, 1.f};

		tr.C.position = Math::Vec3{0.f};
		tr.C.position = transform * Math::Vec4{ tr.C.position, 1.f};
		tr.recalculateNormal();
		vertArray.push_back(tr);

		Triangle tr2;
		tr2.A = tr.A;
		tr2.B = tr.B;
		tr2.C.position = Math::Vec3{ 0.f };
		tr2.C.position.y += height;
		tr2.C.position = transform * Math::Vec4{ tr2.C.position, 1.f};

		tr2.A.color = color;
		tr2.B.color = color;
		tr2.C.color = color;
		vertArray.push_back(tr2);
	}
}
