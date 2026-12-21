#include "ModelLoader.h"

#include <assimp/Importer.hpp>
#include <assimp/config.h>
#include <assimp/GltfMaterial.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <json/value.h>

#include "Animation.h"
#include "ClusterMesh.h"
#include "MeshUtils.h"
#include "MeshLod.h"
#include "MeshVaoRegistry.h"
#include "ModelCache.h"
#include "ModelRelease.h"
#include "ModelText.h"
#include "VoxelModel.h"
#include "logsModule/logger.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/TextureStreaming.h"
#include "componentsModule/ArmatureComponent.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/LoadTrace.h"
#include "core/Params.h"
#include "multithreading/Tasks.h"
#include "renderModule/Limbs.h"
#include "renderModule/SceneAggregates.h"
#include "mathModule/VectorOperations.h"

#include <algorithm>
#include <unordered_map>
#include <functional>
#include <set>
#include <memory>
#include <numeric>
#include <vector>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <tuple>
#include <unordered_set>

using namespace AssetsModule;

// What releaseModel let go of, under a lock of its own: one never held while waiting for the device thread, which
// ModelLoader::mtx is (publish binds meshes under it), so the device thread may take it.
namespace {
	std::mutex gResidencyMutex;
	// How many loaded models use each texture, the textures each model is a user of (counted), and the models whose
	// textures were let go of.
	std::unordered_map<Texture*, int> gUsers;
	std::unordered_map<const Model*, std::vector<Texture*>> gHeld;
	std::unordered_set<const Model*> gReleased;
	// Set on the thread loading models without their textures (loadAllReleased): how many texels across at most the
	// copies they are drawn with meanwhile are (distantTexture).
	thread_local int tDistantTexels = 0;

	// The parts of a model, or of one being loaded, as Model::getLODs has them: those with vertices.
	std::vector<SFE::MeshObject3D*> partsOf(Model& model) {
		std::vector<SFE::MeshObject3D*> parts;
		for (auto& lod : *model.getLODs()) {
			parts.insert(parts.end(), lod.meshes.begin(), lod.meshes.end());
		}
		return parts;
	}

	std::vector<SFE::MeshObject3D*> partsOf(SFE::Tree<SFE::MeshObject3D>& meshes) {
		std::vector<SFE::MeshObject3D*> parts;
		for (auto& node : meshes) {
			if (!node.value.mesh.vertices.empty()) {
				parts.push_back(&node.value);
			}
		}
		return parts;
	}

	// A model's meshes given their clusters, together (buildModelClusters), when the engine is told to: read from the
	// cache or made. After everything else the loader does to the vertices, before anyone sees the model.
	void clusterParts(SFE::Tree<SFE::MeshObject3D>& meshes) {
		static bool& wanted = SFE::Params::value("Geometry", "clusters", false,
			{ "Each model's meshes get their clusters as it loads, read from the cache or made (virtualized geometry); off: none are made" });
		if (!wanted) {
			return;
		}
		std::vector<SFE::Mesh<SFE::Vertex3D>*> parts;
		for (auto* part : partsOf(meshes)) {
			parts.push_back(&part->mesh);
		}
		SFE::buildModelClusters(parts);
	}

	// A model's voxels from `meshes`, its parts as they rest, down to the first level no larger than `finest` (its own
	// units), read from the cache or made. The levels a copy is drawn at by itself cost no more than its triangles at their
	// coarsest: its clusters' roots, or a part's coarsest level, or the part whole. After clusterParts.
	std::shared_ptr<SFE::VoxelModel> makeVoxels(const std::vector<SFE::MeshObject3D*>& meshes, const float finest) {
		std::vector<SFE::VoxelPart> parts;
		SFE::VoxelModelOptions options;
		options.finest = finest;
		for (auto* part : meshes) {
			parts.push_back({ &part->mesh, &part->material });
			const auto& mesh = part->mesh;
			const size_t indices = mesh.clusters && *mesh.clusters ? static_cast<size_t>(mesh.clusters->stats.rootTriangles) * 3
				: !mesh.lodIndices.empty() ? mesh.lodIndices.back().size() : mesh.indices.size();
			options.triangles += static_cast<uint32_t>(indices / 3);
		}
		if (parts.empty()) {
			return nullptr;
		}
		auto voxels = std::make_shared<SFE::VoxelModel>(SFE::voxelModelOf(parts, SFE::VoxelTextures::files(), options));
		return *voxels ? std::move(voxels) : nullptr;
	}

	// A model's far representation (VoxelModel), read from the cache or made, when the engine is told to: of its parts as
	// they rest, so none for a model with an armature, whose shape is its pose. Down to half the voxel of the scene's
	// finest cell for its copies as they are; finer for copies stretched past that when the scene's cells ask, from the
	// model `path` names (VoxelModel::finer: assets live till the end, and the model is the one the path names then).
	std::shared_ptr<const SFE::VoxelModel> voxelsOf(SFE::Tree<SFE::MeshObject3D>& meshes, const Armature& armature, const std::string& path) {
		static bool& wanted = SFE::Params::value("Geometry", "voxels", true,
			{ "Each model gets its voxels (the far representation) as it loads, read from the cache or made; off: none are made, "
				"and the scene's copies drawn at any distance are drawn by their triangles however far" });
		static float& finest = SFE::Params::value("Geometry", "voxelsFinest", SFE::Render::modelVoxelsForCells({}, {}),
			{ .help = "The finest voxels a model is made with for the scene's cells, in its own units: half the voxel of the finest "
				"cell's aggregate. Finer cells stand in nearer, and every model's voxels take about four times the memory a halving. "
				"A model whose copies are stretched is made finer still as the scene asks",
				.min = 0.f, .max = 2.f });
		if (!wanted || !armature.bones.empty()) {
			return nullptr;
		}
		auto voxels = makeVoxels(partsOf(meshes), finest);
		if (voxels) {
			voxels->finer = [path](const float finer) -> std::shared_ptr<const SFE::VoxelModel> {
				auto* model = AssetsManager::instance()->getAsset<Model>(path);
				return model ? makeVoxels(partsOf(const_cast<SFE::Tree<SFE::MeshObject3D>&>(model->getMeshTree())), finer) : nullptr;
			};
		}
		return voxels;
	}

	bool released(const Model* model) {
		std::lock_guard lock(gResidencyMutex);
		return gReleased.contains(model);
	}

	// The textures read from files that the parts' materials name, each once, held: one more user of each -- first those
	// loaded already, so that no model let go of meanwhile takes one away -- then each one let go of read again
	// (TextureHandler::loadTexture reads it back), or read for the first time and held too, and the materials pointed at
	// them. So a model never keeps a texture let go of, whether it was itself let go of or was loading while another one
	// was, and lets go of every one it read when it is let go of, a model from the cache too, whose textures are first
	// read here. A re-take of what a slot names, not a request: one read already is taken as it was read (its own flip
	// and storage, whoever read it first), one not read yet is read as a model's own textures are, unflipped and
	// compressed.
	std::vector<Texture*> hold(const std::vector<SFE::MeshObject3D*>& parts) {
		std::vector<Texture*> textures;
		for (const auto* part : parts) {
			for (const auto& [type, slot] : part->material.materialTextures) {
				auto* texture = slot.path.empty() ? nullptr : AssetsManager::instance()->getAsset<Texture>(slot.path);
				if (texture && std::find(textures.begin(), textures.end(), texture) == textures.end()) {
					textures.push_back(texture);
				}
			}
		}
		{
			std::lock_guard lock(gResidencyMutex);
			for (auto* texture : textures) {
				++gUsers[texture];
			}
		}
		const auto* none = &TextureHandler::instance()->mDefaultTex;
		for (auto* part : parts) {
			for (auto& [type, slot] : part->material.materialTextures) {
				if (slot.path.empty()) {
					continue;
				}
				const auto* cached = AssetsManager::instance()->getAsset<Texture>(slot.path);
				auto* texture = TextureHandler::loadTexture(slot.path, cached ? cached->flip : false,
					cached ? cached->storage : TextureStorage::Streamed);
				slot.texture = texture;
				if (texture != none && std::find(textures.begin(), textures.end(), texture) == textures.end()) {
					std::lock_guard lock(gResidencyMutex);
					++gUsers[texture];
					textures.push_back(texture);
				}
			}
		}
		return textures;
	}

	// The parts' materials pointed at copies of their textures with only the levels `most` texels across or smaller
	// (distantTexture), which are never let go of: what a model whose own were let go of is drawn with.
	void pointAtDistant(const std::vector<SFE::MeshObject3D*>& parts, const int most) {
		for (auto* part : parts) {
			for (auto& [type, slot] : part->material.materialTextures) {
				if (!slot.path.empty()) {
					slot.texture = distantTexture(slot.path, most);
				}
			}
		}
	}

	// A model whose textures were held (hold): their user, till releaseModel lets go of them.
	void counted(const Model& model, std::vector<Texture*> textures) {
		TextureStreaming::heldBy(model.assetPath, textures);
		std::lock_guard lock(gResidencyMutex);
		gReleased.erase(&model);
		gHeld[&model] = std::move(textures);
	}

	// A model published without its textures (loadAllReleased): as releaseModel leaves one, so that its next load reads
	// them. Those put on the device as it was read from its file rather than its cache, which no counted model uses, let
	// go of again.
	void uncounted(Model& model) {
		std::vector<Texture*> textures;
		for (const auto* part : partsOf(model)) {
			for (const auto& [type, slot] : part->material.materialTextures) {
				auto* texture = slot.path.empty() ? nullptr : AssetsManager::instance()->getAsset<Texture>(slot.path);
				if (texture && std::find(textures.begin(), textures.end(), texture) == textures.end()) {
					textures.push_back(texture);
				}
			}
		}
		std::lock_guard lock(gResidencyMutex);
		gReleased.insert(&model);
		for (auto* texture : textures) {
			if (gUsers[texture] <= 0) {
				releaseTexture(*texture);
			}
		}
	}
}

namespace {
	// A glTF names its files as URIs: a space in the name as "%20", "(" as "%28".
	std::string uriDecoded(const std::string& uri) {
		std::string text;
		for (size_t i = 0; i < uri.size(); ++i) {
			if (uri[i] == '%' && i + 2 < uri.size() && std::isxdigit(static_cast<unsigned char>(uri[i + 1]))
				&& std::isxdigit(static_cast<unsigned char>(uri[i + 2]))) {
				text += static_cast<char>(std::stoi(uri.substr(i + 1, 2), nullptr, 16));
				i += 2;
			}
			else {
				text += uri[i];
			}
		}
		return text;
	}

	bool meshHasSkin(const SFE::MeshObject3D& mesh) {
		for (const auto& v : mesh.mesh.vertices) {
			if (v.boneIDs[0] >= 0) {
				return true;
			}
		}
		return false;
	}

	std::string toLowerCopy(std::string s) {
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
			return static_cast<char>(std::tolower(c));
		});
		return s;
	}

	bool looksLikeHair(const std::string& lowerName) {
		static const char* kKeys[] = { "fur", "hair", "whisker", "eyelash", "feather" };
		for (const char* key : kKeys) {
			if (lowerName.find(key) != std::string::npos) {
				return true;
			}
		}
		return false;
	}

	bool looksLikeCutout(const std::string& lowerName) {
		if (looksLikeHair(lowerName)) {
			return true;
		}
		static const char* kKeys[] = { "leaf", "leaves", "grass", "foliage", "decal" };
		for (const char* key : kKeys) {
			if (lowerName.find(key) != std::string::npos) {
				return true;
			}
		}
		return false;
	}

	bool looksLikeGlass(const std::string& lowerName) {
		return lowerName.find("glass") != std::string::npos
			|| lowerName.find("window") != std::string::npos
			|| lowerName.find("transparent") != std::string::npos
			|| lowerName.find("water") != std::string::npos;
	}

	bool looksLikeEye(const std::string& lowerName) {
		if (lowerName.find("eyelash") != std::string::npos
			|| lowerName.find("eyelid") != std::string::npos
			|| lowerName.find("eyebrow") != std::string::npos
			|| lowerName.find("eyelbrow") != std::string::npos) {
			return false;
		}
		return lowerName.find("eyeball") != std::string::npos
			|| lowerName.find("iris") != std::string::npos
			|| lowerName.find("cornea") != std::string::npos
			|| lowerName.find("pupil") != std::string::npos
			|| lowerName.find("sclera") != std::string::npos
			|| lowerName.find("lens") != std::string::npos
			|| lowerName.find("eye") != std::string::npos;
	}

	bool looksLikeMetalnessMap(const Texture* tex) {
		if (!tex || !tex->isValid()) {
			return false;
		}
		// Real metalness is ~0/1. Mid-gray "metal" sidecars are gloss/AO/cavity.
		return tex->fgMean <= 0.12f || tex->fgMean >= 0.85f;
	}

	bool isCardMesh(const SFE::Mesh3D& mesh) {
		if (mesh.vertices.size() < 3) {
			return false;
		}
		SFE::Math::Vec3 mn(1e30f);
		SFE::Math::Vec3 mx(-1e30f);
		for (const auto& v : mesh.vertices) {
			mn.x = (std::min)(mn.x, v.position.x);
			mn.y = (std::min)(mn.y, v.position.y);
			mn.z = (std::min)(mn.z, v.position.z);
			mx.x = (std::max)(mx.x, v.position.x);
			mx.y = (std::max)(mx.y, v.position.y);
			mx.z = (std::max)(mx.z, v.position.z);
		}
		const float ex = mx.x - mn.x;
		const float ey = mx.y - mn.y;
		const float ez = mx.z - mn.z;
		const float thin = (std::min)(ex, (std::min)(ey, ez));
		const float wide = (std::max)(ex, (std::max)(ey, ez));
		if (wide > 1e-5f && thin / wide < 0.045f) {
			return true;
		}
		return false;
	}

	void bakeRigidMesh(SFE::MeshObject3D& mesh) {
		const auto t = mesh.transform;
		if (t == SFE::Math::Mat4(1.f)) {
			return;
		}
		for (auto& vertex : mesh.mesh.vertices) {
			vertex.position = t * vertex.position;
			const auto n = t * SFE::Math::Vec4(vertex.normal, 0.f);
			const auto tan = t * SFE::Math::Vec4(vertex.tangent, 0.f);
			const auto bit = t * SFE::Math::Vec4(vertex.biTangent, 0.f);
			vertex.normal = SFE::Math::normalize(SFE::Math::Vec3(n.x, n.y, n.z));
			vertex.tangent = { tan.x, tan.y, tan.z };
			vertex.biTangent = { bit.x, bit.y, bit.z };
		}
		mesh.transform = SFE::Math::Mat4(1.f);
	}

	void bindUnskinnedMeshes(SFE::Tree<SFE::MeshObject3D>& meshes, const Armature& armature) {
		std::map<std::string, const Bone*> byName;
		for (const auto& bone : armature.bones) {
			byName[bone.name] = &bone;
		}
		const SFE::Math::Mat4 identity(1.f);

		for (auto& node : meshes) {
			auto& mesh = node.value;
			if (mesh.mesh.vertices.empty() || meshHasSkin(mesh)) {
				continue;
			}

			const bool needBake = mesh.transform != identity;
			if (needBake) {
				bakeRigidMesh(mesh);
			}

			const Bone* nearest = nullptr;
			const Bone* deforming = nullptr;
			for (auto* p = &node; p; p = p->parent) {
				const auto it = byName.find(p->value.nodeName);
				if (it == byName.end()) {
					continue;
				}
				if (!nearest) {
					nearest = it->second;
				}
				if (it->second->offset != identity && !deforming) {
					deforming = it->second;
				}
			}
			const Bone* chosen = needBake ? (deforming ? deforming : nearest) : nearest;
			if (chosen) {
				for (auto& v : mesh.mesh.vertices) {
					v.boneIDs[0] = static_cast<int>(chosen->id);
					v.weights[0] = 1.f;
				}
			}
		}
	}
}

SFE::Math::Mat4 ModelLoader::assimpMatToMat4(const aiMatrix4x4& from) {
	SFE::Math::Mat4 to;

	to[0][0] = from.a1; to[1][0] = from.a2; to[2][0] = from.a3; to[3][0] = from.a4;
	to[0][1] = from.b1; to[1][1] = from.b2; to[2][1] = from.b3; to[3][1] = from.b4;
	to[0][2] = from.c1; to[1][2] = from.c2; to[2][2] = from.c3; to[3][2] = from.c4;
	to[0][3] = from.d1; to[1][3] = from.d2; to[2][3] = from.d3; to[3][3] = from.d4;

	return to;
}

namespace {
	// What Assimp does not carry over of a glTF material, put on its material here for readMaterialData: the factor of
	// KHR_materials_diffuse_transmission, how much of the light behind a surface comes through it scattered. By the material's name,
	// as Assimp numbers materials in the order it meets them.
	constexpr const char* kDiffuseTransmission = "$mat.gltf.diffuseTransmission.factor";
	void readDiffuseTransmission(const aiScene& scene, const std::string& path) {
		if (!path.ends_with(".gltf")) {
			return;
		}
		const auto gltf = SFE::FileSystem::readJson(path);
		for (const auto& material : gltf["materials"]) {
			const auto& factor = material["extensions"]["KHR_materials_diffuse_transmission"]["diffuseTransmissionFactor"];
			if (!factor.isNumeric()) {
				continue;
			}
			const float value = std::clamp(factor.asFloat(), 0.f, 1.f);
			const auto name = material.get("name", "").asString();
			for (unsigned int i = 0; i < scene.mNumMaterials; ++i) {
				if (name == scene.mMaterials[i]->GetName().C_Str()) {
					scene.mMaterials[i]->AddProperty(&value, 1, kDiffuseTransmission, 0, 0);
				}
			}
		}
	}

	const aiScene* readScene(Assimp::Importer& import, const std::string& path) {
		import.SetPropertyBool(AI_CONFIG_IMPORT_FBX_PRESERVE_PIVOTS, false);
		const unsigned flags = aiProcess_Triangulate | aiProcess_FlipUVs
			| aiProcess_GenSmoothNormals | aiProcess_LimitBoneWeights;
		const aiScene* scene = import.ReadFile(SFE::FileSystem::resolve(path).string(), flags);
		if (!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode) {
			SFE::LogsModule::Logger::LOG_ERROR("ASSIMP:: %s", import.GetErrorString());
			return nullptr;
		}
		readDiffuseTransmission(*scene, path);
		return scene;
	}

	// Where the files read() looks at on this thread go while it reads a model for its cache (fileThere).
	thread_local std::vector<ModelCache::Source>* tSources = nullptr;

	// Whether a file is there; written down for the model's cache while one is being read (tSources).
	bool fileThere(const std::string& path) {
		if (tSources) {
			tSources->push_back(ModelCache::source(path));
		}
		return SFE::FileSystem::isFileExists(path);
	}

	// A node's extras as the parts' materials read them, each a value written as text.
	struct Extras {
		const std::map<std::string, std::string>& values;
		const std::string* text(const char* key) const {
			const auto it = values.find(key);
			return it != values.end() ? &it->second : nullptr;
		}
		void number(const char* key, float& out) const {
			if (const auto* value = text(key)) {
				out = static_cast<float>(std::strtod(value->c_str(), nullptr));
			}
		}
		void flag(const char* key, bool& out) const {
			if (const auto* value = text(key)) {
				out = *value == "true" || (*value != "false" && std::strtod(value->c_str(), nullptr) != 0.0);
			}
		}
		// The map the extra `key` names, a file beside the model, into `slot` where the material has none there.
		void map(const char* key, const std::string& directory, const SFE::MaterialType slot, SFE::Material& material) const {
			const auto* file = text(key);
			if (!file || material.tryGetTexture(slot)) {
				return;
			}
			const auto path = directory + "/" + *file;
			auto* tex = fileThere(path) ? TextureHandler::loadTexture(path, false, TextureStorage::Streamed) : nullptr;
			if (tex && tex->isValid()) {
				material[slot] = SFE::MaterialTexture{ tex, slot, slot };
				material[slot].path = tex->assetPath;
			}
			else {
				SFE::LogsModule::Logger::LOG_WARNING("ModelLoader: %s %s not read", key, path.c_str());
			}
		}
	};

	// A part's relief and tiling from its node's extras (SFE::Relief, Material::uvScale), each a number written as text:
	// "reliefDepth" metres (none without it), "reliefMid", "reliefSteps", "reliefShade", "reliefEdgePixels", "reliefFar",
	// the switches "reliefParallax", "reliefDepthOffset", "reliefDisplace", "reliefInvert" (0 or 1, true or false), "reliefMap"
	// the height map's file beside the model (its channel "reliefChannels", readChannels), and "uvScale" ("u v", or one for
	// both).
	void readRelief(const Extras& extras, const std::string& directory, SFE::Material& material) {
		if (const auto* scale = extras.text("uvScale")) {
			char* end = nullptr;
			const float u = static_cast<float>(std::strtod(scale->c_str(), &end));
			const float v = end && *end ? static_cast<float>(std::strtod(end, nullptr)) : u;
			if (u != 0.f && v != 0.f) {
				material.uvScale = { u, v };
			}
		}
		auto& relief = material.relief;
		extras.number("reliefDepth", relief.depth);
		if (relief.depth <= 0.f) {
			relief.depth = 0.f;
			return;
		}
		extras.number("reliefMid", relief.mid);
		extras.number("reliefSteps", relief.steps);
		extras.number("reliefShade", relief.shade);
		extras.number("reliefEdgePixels", relief.edgePixels);
		extras.number("reliefFar", relief.far);
		extras.flag("reliefParallax", relief.parallax);
		extras.flag("reliefDepthOffset", relief.depthOffset);
		extras.flag("reliefDisplace", relief.displace);
		extras.flag("reliefInvert", relief.invert);
		extras.map("reliefMap", directory, SFE::HEIGHT, material);
	}

	// A part's fur from its node's extras (SFE::Fur), each a number written as text: "furLength" metres (none without
	// it), "furShells", "furDensity", "furThickness", "furDroop", "furRootShade", "furFar", and "furMap" its length map's
	// file beside the model.
	void readFur(const Extras& extras, const std::string& directory, SFE::Material& material) {
		auto& fur = material.fur;
		extras.number("furLength", fur.length);
		if (fur.length <= 0.f) {
			fur.length = 0.f;
			return;
		}
		extras.number("furShells", fur.shells);
		extras.number("furDensity", fur.density);
		extras.number("furThickness", fur.thickness);
		extras.number("furDroop", fur.droop);
		extras.number("furRootShade", fur.rootShade);
		extras.number("furFar", fur.far);
		extras.map("furMap", directory, SFE::FUR, material);
	}

	// Which channels of their pictures a part's maps are read from (SFE::MapChannels), from its node's extras as letters of
	// rgba: "normalChannels" ("rg": a normal's x and y, its z made again), "roughnessChannels", "metallicChannels",
	// "specularChannels", "occlusionChannels", "reliefChannels" (the relief map's: "a" where its height is an albedo's alpha,
	// that file named in "reliefMap" too), "furChannels". One for a map the part has not, or not letters of rgba, is said
	// and left out.
	void readChannels(const Extras& extras, SFE::Material& material) {
		constexpr std::pair<const char*, SFE::MaterialType> kKeys[] = { { "normalChannels", SFE::NORMALS },
			{ "roughnessChannels", SFE::ROUGHNESS }, { "metallicChannels", SFE::METALLIC }, { "specularChannels", SFE::SPECULAR },
			{ "occlusionChannels", SFE::OCCLUSION }, { "reliefChannels", SFE::HEIGHT }, { "furChannels", SFE::FUR } };
		for (const auto& [key, slot] : kKeys) {
			const auto* letters = extras.text(key);
			if (!letters) {
				continue;
			}
			auto* texture = material.tryGetTexture(slot);
			if (!texture || !SFE::MapChannels::read(*letters, texture->channels)) {
				SFE::LogsModule::Logger::LOG_WARNING("ModelLoader: %s \"%s\": no such map, or not letters of rgba", key, letters->c_str());
			}
		}
	}

	// Every texture file the parts' materials name, to decode ahead, side by side: publish's hold reads them.
	std::vector<std::string> materialFiles(SFE::Tree<SFE::MeshObject3D>& meshes) {
		std::vector<std::string> files;
		for (const auto* part : partsOf(meshes)) {
			for (const auto& [type, slot] : part->material.materialTextures) {
				if (!slot.path.empty()) {
					files.push_back(slot.path);
				}
			}
		}
		return files;
	}
}

AssetsModule::Model* ModelLoader::load(const std::string& path) {
	SFE::LoadTrace::Step step("models");
	auto asset = AssetsManager::instance()->getAsset<Model>(path);
	if (asset && !released(asset)) {
		return asset;
	}

	std::unique_lock lock(mtx);
	if (loading.contains(path)) {
		// Being loaded on another thread: waited for under the lock, so its publish cannot slip in between and leave
		// this waiting for good. That thread waits on the device's for what goes to the device (Render::DeviceThread), so
		// an engine thread -- the device's among them -- does what is queued for it while it waits.
		const bool pumps = SFE::Tasks::is(SFE::Tasks::Thread::Main) || SFE::Tasks::is(SFE::Tasks::Thread::Render);
		for (auto found = loading.find(path); found != loading.end(); found = loading.find(path)) {
			if (!pumps) {
				found->second.wait(lock);
				continue;
			}
			found->second.wait_for(lock, std::chrono::milliseconds(1));
			if (loading.contains(path)) {
				lock.unlock();
				SFE::Tasks::pump();
				lock.lock();
			}
		}
		return AssetsManager::instance()->getAsset<Model>(path);
	}
	// Published, or read back, between the look above and the lock.
	if (asset = AssetsManager::instance()->getAsset<Model>(path); asset && !released(asset)) {
		return asset;
	}

	loading[path];
	lock.unlock();

	// One whose textures were let go of (releaseModel): read again, as a load reads them, before anyone draws it.
	if (asset) {
		counted(*asset, hold(partsOf(*asset)));
		lock.lock();
		loading[path].notify_all();
		loading.erase(path);
		return asset;
	}

	// Its textures decoded side by side first, as loadAll does: a character's are several large ones, and one after
	// another they were most of its load. Kept till it is published, whose hold reads those a cached one names.
	TextureHandler::Predecoded ahead;
	Loaded loaded;
	{
		SFE::LoadTrace::Step cached("model cache");
		loaded.ok = ModelCache::read(path, loaded.meshes, loaded.armature, loaded.animations);
	}
	if (loaded.ok) {
		SFE::LoadTrace::Step decoding("textures");
		ahead = TextureHandler::predecode(materialFiles(loaded.meshes));
	}
	else {
		loaded = Loaded{};
		std::vector<ModelCache::Source> sources;
		Assimp::Importer import;
		ModelCache::watch(import, sources);
		const aiScene* scene = nullptr;
		{
			SFE::LoadTrace::Step files("model files");
			scene = readScene(import, path);
		}
		if (scene) {
			SFE::LoadTrace::Step decoding("textures");
			ahead = TextureHandler::predecode(textureFiles(scene, path));
		}
		{
			SFE::LoadTrace::Step parts("model parts");
			tSources = &sources;
			loaded = read(path, scene);
			tSources = nullptr;
		}
		{
			SFE::LoadTrace::Step levels("model levels");
			finishMeshes(loaded);
		}
		if (loaded.ok) {
			SFE::LoadTrace::Step cached("model cache");
			ModelCache::write(path, loaded.meshes, loaded.armature, loaded.animations, sources);
		}
	}
	SFE::LoadTrace::Step upload("model upload");
	return publish(path, std::move(loaded));
}

void ModelLoader::loadAll(const std::vector<std::string>& paths) {
	SFE::LoadTrace::Step step("models");
	std::vector<std::string> pending;
	{
		std::lock_guard lock(mtx);
		for (const auto& path : paths) {
			if (!AssetsManager::instance()->getAsset<Model>(path) && !loading.contains(path)
				&& std::find(pending.begin(), pending.end(), path) == pending.end()) {
				loading[path];
				pending.push_back(path);
			}
		}
	}
	if (pending.empty()) {
		return;
	}

	// Everything CPU only is done side by side: reading the caches and the files, decoding their textures, the tangents
	// and levels of detail. What reaches the device stays on this thread.
	std::vector<size_t> order(pending.size());
	std::iota(order.begin(), order.end(), size_t{ 0 });
	std::vector<Loaded> loaded(pending.size());
	{
		SFE::LoadTrace::Step cached("model cache");
		SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t i) {
			if (!(loaded[i].ok = ModelCache::read(pending[i], loaded[i].meshes, loaded[i].armature, loaded[i].animations))) {
				loaded[i] = Loaded{};
			}
		});
	}
	// The rest read from their files, and their caches made.
	std::vector<char> fresh(pending.size());
	for (size_t i = 0; i < pending.size(); ++i) {
		fresh[i] = !loaded[i].ok;
	}
	std::vector<std::vector<ModelCache::Source>> sources(pending.size());
	std::vector<std::unique_ptr<Assimp::Importer>> importers(pending.size());
	std::vector<const aiScene*> scenes(pending.size(), nullptr);
	{
		SFE::LoadTrace::Step files("model files");
		SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t i) {
			if (fresh[i]) {
				importers[i] = std::make_unique<Assimp::Importer>();
				ModelCache::watch(*importers[i], sources[i]);
				scenes[i] = readScene(*importers[i], pending[i]);
			}
		});
	}

	std::vector<std::string> textures;
	for (size_t i = 0; i < pending.size(); ++i) {
		const auto files = scenes[i] ? textureFiles(scenes[i], pending[i]) : materialFiles(loaded[i].meshes);
		textures.insert(textures.end(), files.begin(), files.end());
	}
	// Kept till the models are published, whose hold reads those the cached ones name.
	TextureHandler::Predecoded ahead;
	{
		SFE::LoadTrace::Step decoding("textures");
		SFE::LoadTrace::count("texture files", static_cast<long long>(textures.size()));
		if (!tDistantTexels) {
			ahead = TextureHandler::predecode(textures);
		}
		else {
			distantTextures(textures, tDistantTexels);
		}
	}
	{
		SFE::LoadTrace::Step parts("model parts");
		for (size_t i = 0; i < pending.size(); ++i) {
			if (fresh[i]) {
				tSources = &sources[i];
				loaded[i] = read(pending[i], scenes[i]);
				tSources = nullptr;
				importers[i].reset();
			}
		}
	}
	{
		SFE::LoadTrace::Step levels("model levels");
		SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t i) {
			if (fresh[i]) {
				finishMeshes(loaded[i]);
			}
		});
	}
	{
		SFE::LoadTrace::Step cached("model cache");
		SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t i) {
			if (fresh[i] && loaded[i].ok) {
				ModelCache::write(pending[i], loaded[i].meshes, loaded[i].armature, loaded[i].animations, sources[i]);
			}
		});
	}
	SFE::LoadTrace::Step upload("model upload");
	// Room for all their meshes made first, as they are put up (a streamed one its coarsest level): the shared buffers grow
	// once.
	size_t vertices = 0;
	size_t indices = 0;
	for (auto& one : loaded) {
		if (!one.ok) {
			continue;
		}
		for (const auto* part : partsOf(one.meshes)) {
			const auto [partVertices, partIndices] = SFE::MeshVaoRegistry::roomAtLoad(part->mesh);
			vertices += partVertices;
			indices += partIndices;
		}
	}
	SFE::MeshVaoRegistry::instance()->reserve(vertices, indices);
	for (size_t i = 0; i < pending.size(); ++i) {
		publish(pending[i], std::move(loaded[i]));
	}
}

ModelLoader::Loaded ModelLoader::read(const std::string& path, const aiScene* scene) {
	Loaded loaded;
	if (!scene) {
		return loaded;
	}
	auto model = loadModel(scene, SFE::FileSystem::resolve(path).string());
	loaded.meshes = std::move(std::get<0>(model));
	loaded.armature = std::move(std::get<1>(model));
	loaded.animations.reserve(scene->mNumAnimations);
	for (auto i = 0u; i < scene->mNumAnimations; i++) {
		loaded.animations.emplace_back(scene->mAnimations[i]);
	}
	loaded.ok = true;
	return loaded;
}

std::vector<std::string> ModelLoader::textureFiles(const aiScene* scene, const std::string& path) {
	std::vector<std::string> textures;
	const auto directory = SFE::FileSystem::resolve(path).parent_path().string();
	for (unsigned m = 0; m < scene->mNumMaterials; ++m) {
		const auto* material = scene->mMaterials[m];
		for (int type = aiTextureType_NONE; type <= AI_TEXTURE_TYPE_MAX; ++type) {
			for (unsigned t = 0; t < material->GetTextureCount(static_cast<aiTextureType>(type)); ++t) {
				aiString raw;
				material->GetTexture(static_cast<aiTextureType>(type), t, &raw);
				if (raw.length == 0 || raw.C_Str()[0] == '*') {
					continue;
				}
				for (const auto& candidate : textureFileCandidates(raw.C_Str(), directory)) {
					if (SFE::FileSystem::isFileExists(candidate)) {
						textures.push_back(candidate);
						break;
					}
				}
			}
		}
	}
	return textures;
}

// Mesh by mesh side by side: a character is two dozen parts, each welded and given its levels of detail on its own.
void ModelLoader::finishMeshes(Loaded& loaded) {
	std::vector<SFE::MeshObject3D*> parts;
	for (auto& meshNode : loaded.meshes) {
		if (!meshNode.value.mesh.vertices.empty()) {
			parts.push_back(&meshNode.value);
		}
	}
	SFE::Tasks::forEach(parts.begin(), parts.end(), [](SFE::MeshObject3D* part) {
		auto& mesh = *part;
		// Welded before the tangents: MikkTSpace gives each copy of a corner its own, a little apart, and no weld after
		// joins those again.
		SFE::weldMesh(mesh.mesh);
		int tangentUv = 0;
		if (const auto* normals = mesh.material.tryGetTexture(SFE::NORMALS)) {
			tangentUv = normals->uvSet;
		}
		SFE::MeshUtils::generateTangents(&mesh.mesh, tangentUv);

		auto minAABB = SFE::Math::Vec3(std::numeric_limits<float>::max());
		auto maxAABB = SFE::Math::Vec3(std::numeric_limits<float>::lowest());
		for (const auto& vertex : mesh.mesh.vertices) {
			minAABB.x = std::min(minAABB.x, vertex.position.x);
			minAABB.y = std::min(minAABB.y, vertex.position.y);
			minAABB.z = std::min(minAABB.z, vertex.position.z);
			maxAABB.x = std::max(maxAABB.x, vertex.position.x);
			maxAABB.y = std::max(maxAABB.y, vertex.position.y);
			maxAABB.z = std::max(maxAABB.z, vertex.position.z);
		}
		mesh.aabb = SFE::FrustumModule::AABB(minAABB, maxAABB);

		// Model::bindMeshes keeps levels a mesh already has, and with them whether it is seen from one side.
		SFE::markOneSided(mesh.mesh);
		SFE::buildMeshLods(mesh.mesh);
	});
}

AssetsModule::Model* ModelLoader::reload(const std::string& path) {
	Assimp::Importer import;
	const aiScene* scene = readScene(import, path);
	if (!scene) {
		return nullptr;
	}
	auto loaded = read(path, scene);
	finishMeshes(loaded);
	if (!loaded.ok) {
		return nullptr;
	}
	clusterParts(loaded.meshes);
	auto voxels = voxelsOf(loaded.meshes, loaded.armature, path);
	auto textures = hold(partsOf(loaded.meshes));
	auto* model = new Model(std::move(loaded.meshes), std::move(loaded.armature), std::move(loaded.animations), std::move(voxels));
	counted(*model, std::move(textures));
	std::lock_guard lock(mtx);
	AssetsManager::instance()->replaceAsset(path, model);
	return model;
}

AssetsModule::Model* ModelLoader::publish(const std::string& path, Loaded&& loaded) {
	// A plant's limbs, if its model names them (beside it), before its vertices go to the device: each vertex pointed at
	// its limb's place in the store they are all kept in. After the cache, which keeps each model's own numbering.
	if (loaded.ok) {
		std::vector<std::vector<SFE::Vertex3D>*> vertices;
		for (auto* part : partsOf(loaded.meshes)) {
			vertices.push_back(&part->mesh.vertices);
		}
		SFE::Render::Limbs::instance().attach(path, vertices);
		clusterParts(loaded.meshes);
	}
	auto voxels = loaded.ok ? voxelsOf(loaded.meshes, loaded.armature, path) : nullptr;
	// Its textures held before anyone can see it, and outside the lock (hold may wait for the device thread): one let
	// go of since it was read (releaseModel) is read back first.
	auto textures = loaded.ok && !tDistantTexels ? hold(partsOf(loaded.meshes)) : std::vector<Texture*>{};
	if (loaded.ok && tDistantTexels) {
		pointAtDistant(partsOf(loaded.meshes), tDistantTexels);
	}
	// Made outside the lock too: made on a worker, the model waits on the main thread to bind its meshes, and the main
	// thread may be in here meanwhile with a model of its own (a web's veil) -- each waited on the other for good.
	AssetsModule::Model* asset = loaded.ok
		? AssetsManager::instance()->createAsset<Model>(path, std::move(loaded.meshes), std::move(loaded.armature), std::move(loaded.animations), std::move(voxels))
		: nullptr;
	if (asset && tDistantTexels) {
		uncounted(*asset);
	}
	else if (asset) {
		counted(*asset, std::move(textures));
	}
	std::lock_guard lock(mtx);
	loading[path].notify_all();
	loading.erase(path);
	return asset;
}

Model* AssetsModule::modelAsItIs(const std::string& path) {
	auto* model = AssetsManager::instance()->getAsset<Model>(path);
	return model ? model : ModelLoader::instance()->load(path);
}

void AssetsModule::loadAllReleased(const std::vector<std::string>& paths, const int most) {
	tDistantTexels = most;
	ModelLoader::instance()->loadAll(paths);
	tDistantTexels = 0;
}

void AssetsModule::releaseModel(const std::string& path, const int most) {
	auto* model = AssetsManager::instance()->getAsset<Model>(path);
	if (!model) {
		return;
	}
	{
		std::lock_guard lock(gResidencyMutex);
		// Once, and only one counted (published here): one still being read back is let go of already.
		const auto held = gHeld.find(model);
		if (held == gHeld.end() || !gReleased.insert(model).second) {
			return;
		}
		for (auto* texture : held->second) {
			if (auto& users = gUsers[texture]; --users <= 0) {
				users = 0;
				releaseTexture(*texture);
			}
		}
	}
	TextureStreaming::heldBy(path, {});
	pointAtDistant(partsOf(*model), most);
}

std::tuple<SFE::Tree<SFE::MeshObject3D>, Armature> ModelLoader::loadModel(const aiScene* scene, const std::string& path) {
	const auto directory = std::filesystem::path(path).parent_path().string();

	SFE::Tree<SFE::MeshObject3D> meshes;
	Armature armat;

	processNode(scene->mRootNode, scene, directory, std::filesystem::path(path).stem().string(), meshes, armat);
	finalizeArmature(scene, armat);
	AssetsModule::ModelText::add(meshes);
	bindUnskinnedMeshes(meshes, armat);

	return { meshes, armat };
}


void ModelLoader::processNode(aiNode* node, const aiScene* scene, const std::string& directory, const std::string& atlasStem, SFE::Tree<SFE::MeshObject3D>& meshes, Armature& armature) {
	meshes.value.nodeName = node->mName.C_Str();
	if (const aiMetadata* meta = node->mMetaData) {
		for (unsigned int i = 0; i < meta->mNumProperties; i++) {
			const aiMetadataEntry& entry = meta->mValues[i];
			std::string value;
			switch (entry.mType) {
			case AI_AISTRING: value = static_cast<const aiString*>(entry.mData)->C_Str(); break;
			case AI_BOOL: value = *static_cast<const bool*>(entry.mData) ? "1" : "0"; break;
			case AI_INT32: value = std::to_string(*static_cast<const int32_t*>(entry.mData)); break;
			case AI_UINT64: value = std::to_string(*static_cast<const uint64_t*>(entry.mData)); break;
			case AI_INT64: value = std::to_string(*static_cast<const int64_t*>(entry.mData)); break;
			case AI_FLOAT: value = std::to_string(*static_cast<const float*>(entry.mData)); break;
			case AI_DOUBLE: value = std::to_string(*static_cast<const double*>(entry.mData)); break;
			default: continue;
			}
			meshes.value.extras[meta->mKeys[i].C_Str()] = std::move(value);
		}
	}
	{
		const auto local = assimpMatToMat4(node->mTransformation);
		if (meshes.parent) {
			meshes.value.transform = meshes.parent->value.transform * local;
		}
		else {
			meshes.value.transform = local;
		}
	}

	for (unsigned int i = 0; i < node->mNumMeshes; i++) {
		SFE::MeshObject3D* dst = &meshes.value;
		if (i > 0 || !meshes.value.mesh.vertices.empty()) {
			meshes.addChild({});
			meshes.children.front().value.transform = meshes.value.transform;
			meshes.children.front().value.nodeName = meshes.value.nodeName;
			dst = &meshes.children.front().value;
		}
		processMesh(scene->mMeshes[node->mMeshes[i]], scene, directory, atlasStem, *dst, armature);
		// Its cut-outs crossed cards that fade turned edge-on to the eye (Material::edgeFade): the node's extras say so,
		// as glTF has no word for it and a material's own extras do not come through.
		if (const auto fade = meshes.value.extras.find("edgeFade"); fade != meshes.value.extras.end()) {
			dst->material.edgeFade = dst->material.alphaCutout && (fade->second == "true" || std::strtod(fade->second.c_str(), nullptr) != 0.0);
		}
		// Its own light a fill of its shade (Material::fillLight), for each of its materials: the node's extras say so too.
		if (const auto fill = meshes.value.extras.find("fillLight"); fill != meshes.value.extras.end()) {
			dst->material.fillLight = fill->second == "true" || std::strtod(fill->second.c_str(), nullptr) != 0.0;
		}
		// Its relief and tiling (Material::relief, uvScale), and its fur (Material::fur): the node's extras too, glTF
		// having no height map and no fur.
		const Extras extras{ meshes.value.extras };
		readRelief(extras, directory, dst->material);
		readFur(extras, directory, dst->material);
		readChannels(extras, dst->material);
		// How much of each of its materials is skin (Material::skin), 0 to 1: the node's extras "skin", glTF having no word
		// for it either. None without it: nothing is taken for skin by its colour.
		extras.number("skin", dst->material.skin);
		dst->material.skin = std::clamp(dst->material.skin, 0.f, 1.f);
	}

	for (unsigned int i = 0; i < node->mNumChildren; i++) {
		meshes.addChild({});
		processNode(node->mChildren[i], scene, directory, atlasStem, meshes.children.front(), armature);
	}
}

void ModelLoader::readBonesData(std::vector<SFE::Vertex3D>& vertices, aiMesh* mesh, Armature& armature) {
	auto& bones = armature.bones;
	bones.reserve(mesh->mNumBones);

	std::map<std::string, int> bonesIds;

	for (const auto& bone : bones) {
		bonesIds[bone.name] = bone.id;
	}

	for (auto boneIndex = 0u; boneIndex < mesh->mNumBones; ++boneIndex) {
		uint32_t boneID;
		const auto meshBone = mesh->mBones[boneIndex];
		std::string boneName = meshBone->mName.C_Str();
		auto id = bonesIds.find(boneName);
		if (id == bonesIds.end()) {
			boneID = static_cast<uint32_t>(bones.size());

			Bone bone;

			bone.offset = assimpMatToMat4(meshBone->mOffsetMatrix);
			bone.name = boneName;
			bone.id = boneID;
			
			bones.push_back(bone);

			bonesIds[boneName] = boneID;
		}
		else {
			boneID = id->second;
		}

		assert(boneID != -1);
		const auto weights = meshBone->mWeights;

		for (auto weightIndex = 0u; weightIndex < meshBone->mNumWeights; ++weightIndex) {
			const auto vertexId = weights[weightIndex].mVertexId;
			const auto weight = weights[weightIndex].mWeight;
			if (vertexId >= vertices.size()) {
				assert(vertexId < vertices.size());
				continue;
			}
			
			for (int i = 0; i < 4; ++i) {
				if (vertices[vertexId].boneIDs[i] < 0) {
					vertices[vertexId].weights[i] = weight;
					vertices[vertexId].boneIDs[i] = boneID;
					break;
				}
			}
		}
	}
}

void ModelLoader::finalizeArmature(const aiScene* scene, Armature& armature) {
	if (!scene || !scene->mRootNode || armature.bones.empty()) {
		return;
	}

	constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
	std::map<std::string, uint32_t> bonesIds;
	for (const auto& bone : armature.bones) {
		bonesIds[bone.name] = bone.id;
	}

	auto tryAddNode = [&](const aiNode* node) {
		if (!node) {
			return;
		}
		const std::string name = node->mName.C_Str();
		if (name.empty() || bonesIds.contains(name)) {
			return;
		}
		Bone bone;
		bone.name = name;
		bone.id = static_cast<uint32_t>(armature.bones.size());
		bone.offset = SFE::Math::Mat4(1.f);
		bone.transform = assimpMatToMat4(node->mTransformation);
		armature.bones.push_back(bone);
		bonesIds[name] = bone.id;
	};

	tryAddNode(scene->mRootNode);

	const size_t deformingCount = armature.bones.size();
	for (size_t i = 0; i < deformingCount; ++i) {
		const aiNode* node = scene->mRootNode->FindNode(armature.bones[i].name.c_str());
		while (node) {
			tryAddNode(node);
			node = node->mParent;
		}
	}

	for (auto& bone : armature.bones) {
		bone.parentBoneIdx = kNone;
		bone.childrenBones.clear();
		if (const aiNode* node = scene->mRootNode->FindNode(bone.name.c_str())) {
			bone.transform = assimpMatToMat4(node->mTransformation);
			if (node->mParent) {
				const auto it = bonesIds.find(node->mParent->mName.C_Str());
				if (it != bonesIds.end()) {
					bone.parentBoneIdx = it->second;
				}
			}
		}
	}

	for (auto& bone : armature.bones) {
		if (bone.parentBoneIdx != kNone && bone.parentBoneIdx < armature.bones.size()) {
			armature.bones[bone.parentBoneIdx].childrenBones.push_back(bone.id);
		}
	}

	armature.transform = SFE::Math::Mat4(1.f);
}

void ModelLoader::readMaterialData(SFE::Material& material, aiMaterial* assimpMaterial, const std::string& directory, const std::string& atlasStem, const std::string& meshName) {
	bool diffuseHasAlpha = false;
	bool diffuseCutoutAlpha = false;
	material.name = assimpMaterial->GetName().C_Str();

	aiString alphaMode;
	const bool gltfPbr = assimpMaterial->Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == AI_SUCCESS;
	material.gltfPbr = gltfPbr;
	const std::string am = alphaMode.C_Str();

	auto onDiffuse = [&](const Texture* tex) {
		if (!tex) {
			return;
		}
		if (tex->hasAlpha) {
			diffuseHasAlpha = true;
		}
		if (tex->hasCutoutAlpha) {
			diffuseCutoutAlpha = true;
		}
	};

	auto bindFirst = [&](SFE::MaterialType type, const std::vector<Texture*>& maps, aiTextureType uvType) {
		if (maps.empty() || material.tryGetTexture(type)) {
			return;
		}
		if (!gltfPbr && type == SFE::METALLIC && !looksLikeMetalnessMap(maps.front())) {
			return;
		}
		int uv = 0;
		assimpMaterial->Get(AI_MATKEY_UVWSRC(uvType, 0), uv);
		material[type] = SFE::MaterialTexture{ maps.front(), type, type, uv };
		material[type].path = maps.front()->assetPath;
		if (type == SFE::DIFFUSE) {
			onDiffuse(maps.front());
		}
	};

	auto tryFiles = [&](SFE::MaterialType type, const std::vector<std::string>& names) {
		if (material.tryGetTexture(type)) {
			return;
		}
		for (const auto& name : names) {
			if (name.empty()) {
				continue;
			}
			const std::string path = directory + "/" + name;
			if (!fileThere(path)) {
				continue;
			}
			auto* tex = TextureHandler::loadTexture(path, false, TextureStorage::Streamed);
			if (tex && tex->isValid()) {
				if (!gltfPbr && type == SFE::METALLIC && !looksLikeMetalnessMap(tex)) {
					continue;
				}
				material[type] = SFE::MaterialTexture{ tex, type, type };
				material[type].path = tex->assetPath;
				if (type == SFE::DIFFUSE) {
					onDiffuse(tex);
				}
				return;
			}
		}
	};

	auto sidecarNames = [](const std::string& prefix, std::initializer_list<const char*> suffixes) {
		std::vector<std::string> out;
		if (prefix.empty()) {
			return out;
		}
		out.reserve(suffixes.size() * 2);
		std::string us = prefix;
		std::string sp = prefix;
		std::replace(us.begin(), us.end(), ' ', '_');
		std::replace(sp.begin(), sp.end(), '_', ' ');
		for (const char* suffix : suffixes) {
			out.push_back(prefix + suffix);
			if (us != prefix) {
				out.push_back(us + suffix);
			}
			if (sp != prefix && sp != us) {
				out.push_back(sp + suffix);
			}
		}
		return out;
	};

	auto tryPrefix = [&](const std::string& prefix) {
		if (prefix.empty()) {
			return;
		}
		tryFiles(SFE::DIFFUSE, sidecarNames(prefix, {
			"_Base_Color.png", "_BaseColor.png", "_albedo.png", "_color.png", "_diffuse.png"
		}));
		tryFiles(SFE::NORMALS, sidecarNames(prefix, { "_Normal.png", "_Normal_OpenGL.png", "_normal.png" }));
		tryFiles(SFE::ROUGHNESS, sidecarNames(prefix, { "_Roughness.png", "_rough.png" }));
		tryFiles(SFE::METALLIC, sidecarNames(prefix, { "_Metallic.png", "_metal.png" }));
		tryFiles(SFE::SPECULAR, sidecarNames(prefix, { "_Specular.png", "_spec.png" }));
		tryFiles(SFE::SUBSURFACE, sidecarNames(prefix, { "_subsur.png", "_sss.png", "_subsurface.png" }));
	};

	aiTextureType diffuseType = aiTextureType_BASE_COLOR;
	auto diffuseMaps = loadMaterialTextures(assimpMaterial, aiTextureType_BASE_COLOR, directory);
	if (diffuseMaps.empty()) {
		diffuseMaps = loadMaterialTextures(assimpMaterial, aiTextureType_DIFFUSE, directory);
		diffuseType = aiTextureType_DIFFUSE;
	}
	bindFirst(SFE::DIFFUSE, diffuseMaps, diffuseType);

	auto specularMaps = loadMaterialTextures(assimpMaterial, aiTextureType_SPECULAR, directory);
	bindFirst(SFE::SPECULAR, specularMaps, aiTextureType_SPECULAR);

	aiTextureType roughType = aiTextureType_DIFFUSE_ROUGHNESS;
	aiTextureType metalType = aiTextureType_METALNESS;
	auto roughnessMaps = loadMaterialTextures(assimpMaterial, aiTextureType_DIFFUSE_ROUGHNESS, directory);
	auto metallicMaps = loadMaterialTextures(assimpMaterial, aiTextureType_METALNESS, directory);
	auto packedMaps = loadMaterialTextures(assimpMaterial, aiTextureType_UNKNOWN, directory);
	if (roughnessMaps.empty()) {
		roughnessMaps = packedMaps;
		roughType = aiTextureType_UNKNOWN;
	}
	if (metallicMaps.empty()) {
		metallicMaps = packedMaps;
		metalType = aiTextureType_UNKNOWN;
	}
	bindFirst(SFE::ROUGHNESS, roughnessMaps, roughType);
	bindFirst(SFE::METALLIC, metallicMaps, metalType);

	// glTF only, so an FBX or OBJ lightmap never darkens a model. Assimp 5 reads the occlusionTexture as a lightmap.
	if (gltfPbr) {
		aiTextureType aoType = aiTextureType_LIGHTMAP;
		auto aoMaps = loadMaterialTextures(assimpMaterial, aoType, directory);
		if (aoMaps.empty()) {
			aoType = aiTextureType_AMBIENT_OCCLUSION;
			aoMaps = loadMaterialTextures(assimpMaterial, aoType, directory);
		}
		bindFirst(SFE::OCCLUSION, aoMaps, aoType);
	}

	aiTextureType normalType = aiTextureType_NORMALS;
	auto normalMaps = loadMaterialTextures(assimpMaterial, aiTextureType_NORMALS, directory);
	if (normalMaps.empty()) {
		normalMaps = loadMaterialTextures(assimpMaterial, aiTextureType_NORMAL_CAMERA, directory);
		normalType = aiTextureType_NORMAL_CAMERA;
	}
	bindFirst(SFE::NORMALS, normalMaps, normalType);

	auto opacityMaps = loadMaterialTextures(assimpMaterial, aiTextureType_OPACITY, directory);
	if (!opacityMaps.empty() && opacityMaps.front()->hasAlpha) {
		diffuseHasAlpha = true;
	}

	aiString matName;
	assimpMaterial->Get(AI_MATKEY_NAME, matName);
	const std::string n = matName.C_Str();
	if (!gltfPbr) {
		tryPrefix(n);
		if (!atlasStem.empty() && toLowerCopy(atlasStem) != toLowerCopy(n)) {
			tryPrefix(atlasStem);
		}
	}

	float opacity = 1.f;
	assimpMaterial->Get(AI_MATKEY_OPACITY, opacity);
	float ior = 1.5f;
	assimpMaterial->Get(AI_MATKEY_REFRACTI, ior);
	float transmission = 0.f;
	assimpMaterial->Get(AI_MATKEY_TRANSMISSION_FACTOR, transmission);

	assimpMaterial->Get(kDiffuseTransmission, 0, 0, material.translucency);

	const std::string nl = toLowerCopy(n);
	const std::string meshLower = toLowerCopy(meshName);
	const bool nameGlass = !gltfPbr && (looksLikeGlass(nl) || looksLikeGlass(meshLower));
	const bool nameHair = !gltfPbr && (looksLikeHair(nl) || looksLikeHair(meshLower));
	const bool nameCutout = !gltfPbr && (nameHair || looksLikeCutout(nl) || looksLikeCutout(meshLower));

	material.opacity = opacity;
	material.ior = ior > 1.f ? ior : 1.5f;
	material.hasDiffuseAlpha = diffuseHasAlpha;

	float roughFactor = 0.f;
	const bool hasRoughFactor = assimpMaterial->Get(AI_MATKEY_ROUGHNESS_FACTOR, roughFactor) == AI_SUCCESS;
	if (hasRoughFactor) {
		material.roughness = (std::max)(0.04f, (std::min)(1.f, roughFactor));
	}
	else if (!material.tryGetTexture(SFE::ROUGHNESS) && !material.tryGetTexture(SFE::DIFFUSE)) {
		float shininess = 0.f;
		if (assimpMaterial->Get(AI_MATKEY_SHININESS, shininess) == AI_SUCCESS && shininess > 1.f) {
			material.roughness = (std::max)(0.04f, (std::min)(1.f, std::sqrt(2.f / (shininess + 2.f))));
		}
	}

	float metalFactor = 0.f;
	if (assimpMaterial->Get(AI_MATKEY_METALLIC_FACTOR, metalFactor) == AI_SUCCESS) {
		material.metallic = (std::max)(0.f, (std::min)(1.f, metalFactor));
	}

	float specFactor = 1.f;
	if (assimpMaterial->Get(AI_MATKEY_SPECULAR_FACTOR, specFactor) == AI_SUCCESS) {
		material.specFactor = (std::max)(0.f, (std::min)(1.f, specFactor));
	}

	float cc = 0.f;
	if (assimpMaterial->Get(AI_MATKEY_CLEARCOAT_FACTOR, cc) == AI_SUCCESS && cc > 0.f) {
		material.clearcoat = (std::max)(0.f, (std::min)(1.f, cc));
		float ccRough = 0.04f;
		assimpMaterial->Get(AI_MATKEY_CLEARCOAT_ROUGHNESS_FACTOR, ccRough);
		material.clearcoatRough = (std::max)(0.04f, (std::min)(1.f, ccRough));
	}

	if (gltfPbr) {
		aiColor4D baseColor;
		if (assimpMaterial->Get(AI_MATKEY_BASE_COLOR, baseColor) == AI_SUCCESS) {
			material.baseColor = { baseColor.r, baseColor.g, baseColor.b };
		}
		// emissiveFactor times KHR_materials_emissive_strength, which Blender writes for a strength past 1.
		aiColor4D emissive;
		if (assimpMaterial->Get(AI_MATKEY_COLOR_EMISSIVE, emissive) == AI_SUCCESS) {
			float strength = 1.f;
			assimpMaterial->Get(AI_MATKEY_EMISSIVE_INTENSITY, strength);
			material.emissive = SFE::Math::Vec3{ emissive.r, emissive.g, emissive.b } * strength;
		}
		bindFirst(SFE::EMISSIVE, loadMaterialTextures(assimpMaterial, aiTextureType_EMISSIVE, directory), aiTextureType_EMISSIVE);
		material.transparent = am == "BLEND";
		material.alphaCutout = am == "MASK";
		material.alphaFromMaps = false;
		material.alphaDither = false;
		// A cutoff means something to a MASK material alone. Assimp reports glTF's default of 0.5 for every material, and
		// an opaque one taken at its word was drawn as a cut-out: no early depth test, and no metal -- cut-outs are matte.
		if (material.alphaCutout) {
			float cutoff = 0.5f;
			assimpMaterial->Get(AI_MATKEY_GLTF_ALPHACUTOFF, cutoff);
			material.alphaCutoff = cutoff;
		}
		// Deferred has no general alpha blend. BLEND foliage/decals/windows would
		// otherwise go through the glass IOR pass and lose their albedo.
		if (material.transparent && transmission <= 0.01f) {
			material.transparent = false;
			material.alphaCutout = true;
			material.opacity = 1.f;
			if (material.alphaCutoff <= 0.f) {
				material.alphaCutoff = 0.5f;
			}
		}
		// A cut-out with a thickness under it (KHR_materials_volume) bounds a body: the outside of a tuft of needles, not
		// a thin leaf (Material::thick). glTF calls a surface of no thickness thin-walled.
		float thickness = 0.f;
		if (material.alphaCutout && assimpMaterial->Get(AI_MATKEY_VOLUME_THICKNESS_FACTOR, thickness) == AI_SUCCESS) {
			material.thick = thickness > 0.f;
		}
		// And how thick that body is at each texel: its thickness texture's green, a share of the factor. Where it is as
		// thick as the factor no sun comes through (a twig drawn among the needles), where it is not thick at all as much
		// as the material lets through (sfeThrough). In the subsurface's place, which a cut-out never reads for its own; none
		// there reads as no thickness anywhere.
		aiString thicknessFile;
		unsigned int thicknessUv = 0;
		if (material.thick && assimpMaterial->GetTexture(AI_MATKEY_VOLUME_THICKNESS_TEXTURE, &thicknessFile, nullptr, &thicknessUv) == AI_SUCCESS
			&& thicknessFile.length > 0 && thicknessFile.C_Str()[0] != '*') {
			auto* const fallback = &TextureHandler::instance()->mDefaultTex;
			for (const auto& candidate : textureFileCandidates(thicknessFile.C_Str(), directory)) {
				auto* const tex = fileThere(candidate) ? TextureHandler::loadTexture(candidate, false, TextureStorage::Streamed) : nullptr;
				if (tex && tex != fallback && tex->isValid()) {
					material[SFE::SUBSURFACE] = SFE::MaterialTexture{ tex, SFE::SUBSURFACE, SFE::SUBSURFACE, static_cast<int>(thicknessUv) };
					material[SFE::SUBSURFACE].path = tex->assetPath;
					break;
				}
			}
		}
	} else {
		const bool maskMode = am == "MASK" || nameCutout || diffuseCutoutAlpha || !opacityMaps.empty();
		const bool blendMode = am == "BLEND" || nameGlass || transmission > 0.01f
			|| (opacity > 0.05f && opacity < 0.99f);
		if (maskMode && !nameGlass && transmission <= 0.01f) {
			material.transparent = false;
			material.alphaCutout = true;
			material.opacity = 1.f;
			material.alphaFromMaps = !diffuseHasAlpha && !diffuseCutoutAlpha;
			material.alphaDither = nameHair;
		}
		else {
			material.transparent = blendMode;
			material.alphaCutout = !material.transparent && (am == "MASK" || nameCutout);
		}

		if (nameHair) {
			material.metallic = 0.f;
			material.materialTextures.erase(SFE::METALLIC);
			material.materialTextures.erase(SFE::ROUGHNESS);
			if (!material.alphaFromMaps) {
				material.materialTextures.erase(SFE::SPECULAR);
			}
			material.roughness = (std::max)(material.roughness, 0.9f);
		}
	}
}

void ModelLoader::readIndicesData(std::vector<unsigned>& indices, unsigned numFaces, aiFace* faces) {
	indices.clear();
	indices.reserve(numFaces * 3);
	for (auto i = 0u; i < numFaces; i++) {
		const auto& face = faces[i];
		for (auto j = 0u; j < face.mNumIndices; j++) {
			indices.push_back(face.mIndices[j]);
		}
	}
}

void ModelLoader::readVerticesData(std::vector<SFE::Vertex3D>& vertices, unsigned numVertices, aiMesh* assimpMesh) {
	vertices.resize(numVertices);

	for (unsigned int i = 0; i < numVertices; i++) {
		auto& vertex = vertices[i];

		auto newPos =/* meshNode->mTransformation **/ assimpMesh->mVertices[i];
		// process vertex positions, normals and texture coordinates
		vertex.position.x = newPos.x;
		vertex.position.y = newPos.y;
		vertex.position.z = newPos.z;

		if (assimpMesh->mTextureCoords[0]) {
			vertex.texCoords.x = assimpMesh->mTextureCoords[0][i].x;
			vertex.texCoords.y = assimpMesh->mTextureCoords[0][i].y;
		}
		if (assimpMesh->mTextureCoords[1]) {
			vertex.texCoords1.x = assimpMesh->mTextureCoords[1][i].x;
			vertex.texCoords1.y = assimpMesh->mTextureCoords[1][i].y;
		}
		else {
			vertex.texCoords1 = vertex.texCoords;
		}
		// Its colour, what a plant's model names its vertices' limbs by (renderModule/Limbs.h).
		if (assimpMesh->mColors[0]) {
			const auto& colour = assimpMesh->mColors[0][i];
			vertex.color = { colour.r, colour.g, colour.b, colour.a };
		}

		if (assimpMesh->mNormals) {
			vertex.normal.x = assimpMesh->mNormals[i].x;
			vertex.normal.y = assimpMesh->mNormals[i].y;
			vertex.normal.z = assimpMesh->mNormals[i].z;
		}

		if (assimpMesh->mTangents) {
			vertex.tangent.x = assimpMesh->mTangents[i].x;
			vertex.tangent.y = assimpMesh->mTangents[i].y;
			vertex.tangent.z = assimpMesh->mTangents[i].z;
		}

		if (assimpMesh->mBitangents) {
			vertex.biTangent.x = assimpMesh->mBitangents[i].x;
			vertex.biTangent.y = assimpMesh->mBitangents[i].y;
			vertex.biTangent.z = assimpMesh->mBitangents[i].z;
		}
		else if (assimpMesh->mTangents && assimpMesh->mNormals) {
			vertex.biTangent = SFE::Math::cross(vertex.normal, vertex.tangent);
		}
	}
}

void ModelLoader::processMesh(aiMesh* assimpMesh, const aiScene* scene, const std::string& directory, const std::string& atlasStem, SFE::MeshObject3D& meshObject, Armature& armature) {
	readVerticesData(meshObject.mesh.vertices, assimpMesh->mNumVertices, assimpMesh);
	readIndicesData(meshObject.mesh.indices, assimpMesh->mNumFaces, assimpMesh->mFaces);
	readBonesData(meshObject.mesh.vertices, assimpMesh, armature);
	std::string meshName = assimpMesh->mName.C_Str();
	if (!meshObject.nodeName.empty()) {
		meshName += " ";
		meshName += meshObject.nodeName;
	}
	readMaterialData(meshObject.material, scene->mMaterials[assimpMesh->mMaterialIndex], directory, atlasStem, meshName);
	// Tangents come later, in finishMeshes: they need nothing but the mesh and take most of a load's time.
	if (meshObject.material.gltfPbr) {
		return;
	}
	const std::string meshLower = toLowerCopy(meshName);
	if (looksLikeEye(meshLower)) {
		meshObject.material.materialTextures.erase(SFE::NORMALS);
		meshObject.material.materialTextures.erase(SFE::ROUGHNESS);
		meshObject.material.materialTextures.erase(SFE::METALLIC);
		meshObject.material.materialTextures.erase(SFE::SPECULAR);
		meshObject.material.materialTextures.erase(SFE::SUBSURFACE);
		meshObject.material.metallic = 0.f;
		meshObject.material.roughness = 0.28f;
		meshObject.material.transparent = false;
		meshObject.material.alphaCutout = false;
		meshObject.material.alphaFromMaps = false;
		meshObject.material.alphaDither = false;
	}
	else if (isCardMesh(meshObject.mesh)) {
		meshObject.material.transparent = false;
		meshObject.material.alphaCutout = true;
		meshObject.material.alphaDither = true;
		if (!meshObject.material.hasDiffuseAlpha) {
			meshObject.material.alphaFromMaps = true;
		}
		meshObject.material.metallic = 0.f;
		meshObject.material.materialTextures.erase(SFE::METALLIC);
		if (!meshObject.material.alphaFromMaps) {
			meshObject.material.materialTextures.erase(SFE::ROUGHNESS);
			meshObject.material.materialTextures.erase(SFE::SPECULAR);
			meshObject.material.roughness = (std::max)(meshObject.material.roughness, 0.9f);
		}
	}
}

std::vector<std::string> ModelLoader::textureFileCandidates(const std::string& raw, const std::string& directory) {
	std::vector<std::string> candidates;
	for (const auto& name : { raw, uriDecoded(raw) }) {
		std::string filename = name;
		if (const auto pos = name.find_last_of("/\\"); pos != std::string::npos) {
			filename = name.substr(pos + 1);
		}
		std::string relative = name;
		std::replace(relative.begin(), relative.end(), '\\', '/');
		candidates.insert(candidates.end(), { name, directory + "/" + filename, directory + "/" + relative, directory + "/textures/" + filename });
	}
	return candidates;
}

std::vector<Texture*> ModelLoader::loadMaterialTextures(aiMaterial* mat, aiTextureType type, const std::string& directory) {
	std::vector<Texture*> textures;
	auto* defaultTex = &TextureHandler::instance()->mDefaultTex;
	auto tryLoad = [defaultTex](const std::string& path) -> Texture* {
		if (path.empty() || !fileThere(path)) {
			return nullptr;
		}
		auto* tex = TextureHandler::loadTexture(path, false, TextureStorage::Streamed);
		if (tex && tex != defaultTex && tex->isValid()) {
			return tex;
		}
		return nullptr;
	};

	for (unsigned int i = 0; i < mat->GetTextureCount(type); i++) {
		aiString str;
		mat->GetTexture(type, i, &str);

		std::string raw = str.C_Str();
		if (raw.empty() || raw[0] == '*') {
			continue;
		}
		Texture* tex = nullptr;
		for (const auto& candidate : textureFileCandidates(raw, directory)) {
			if ((tex = tryLoad(candidate))) {
				break;
			}
		}
		if (tex) {
			textures.emplace_back(tex);
		}
	}
	return textures;
}
