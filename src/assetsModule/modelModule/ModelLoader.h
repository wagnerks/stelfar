#pragma once

#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <unordered_map>
#include <assimp/material.h>
#include <assimp/mesh.h>

#include "containersModule/Singleton.h"
#include "assetsModule/AssetsManager.h"
#include "assetsModule/modelModule/Model.h"
#include "Animation.h"
#include "assetsModule/TextureHandler.h"

struct aiMaterial;
struct aiMesh;
struct aiScene;
struct aiNode;

namespace AssetsModule {
	class ModelLoader : public SFE::Singleton<ModelLoader> {
	public:
		static SFE::Math::Mat4 assimpMatToMat4(const aiMatrix4x4& from);

		AssetsModule::Model* load(const std::string& path);
		// Whether load has nothing to read: the model is in, with its own textures. Any thread.
		static bool ready(const std::string& path);
		// Loads every model not loaded yet, all of it side by side: their files, their textures, what is made of them; their
		// meshes go to the device together. `distantTexels`: without textures of their own, drawn with copies of them that
		// many texels across at most, as releaseModel leaves a model (AssetsModule::loadAllReleased). From the thread the
		// device is used from, like load.
		void loadAll(const std::vector<std::string>& paths, int distantTexels = 0);
		// A model read from its file again, made the asset its path names (AssetsManager::replaceAsset); nullptr when
		// the file does not read. Nothing made from the old one is touched here: PropertiesModule::ModelBinding::reload does that.
		// From the device thread, between frames.
		AssetsModule::Model* reload(const std::string& path);
		std::map<std::string, std::condition_variable> loading;
		std::mutex mtx;
	private:
		// A model between reading its file and becoming an asset.
		struct Loaded {
			SFE::Tree<SFE::MeshObject3D> meshes;
			Armature armature;
			std::vector<Animation> animations;
			bool ok = false;
		};
		// A model made, its textures held, its meshes to be put on the device (Model::putUp) before anyone is told of it.
		struct Made {
			AssetsModule::Model* model = nullptr; // none where it did not read
			std::vector<Texture*> textures;
		};
		// Loading in steps, each on any thread, many models side by side: read makes it of its file, textures and all,
		// finishMeshes gives its meshes their levels, make the model of it; then, its meshes put up, publish ends the load.
		static Loaded read(const std::string& path, const aiScene* scene);
		static void finishMeshes(Loaded& loaded);
		static Made make(const std::string& path, Loaded&& loaded, int distantTexels);
		AssetsModule::Model* publish(const std::string& path, Made&& made, int distantTexels);
		// Every texture file a scene's materials name that is there on disk, to load ahead, side by side.
		static std::vector<std::string> textureFiles(const aiScene* scene, const std::string& path);
		// The files a texture a material names may be, in the order they are tried.
		static std::vector<std::string> textureFileCandidates(const std::string& raw, const std::string& directory);
		static std::tuple<SFE::Tree<SFE::MeshObject3D>, Armature> loadModel(const aiScene* scene, const std::string& path);

		static void processNode(aiNode* node, const aiScene* scene, const std::string& directory, const std::string& atlasStem, SFE::Tree<SFE::MeshObject3D>& meshes, Armature& armature);
		static void processMesh(aiMesh* assimpMesh, const aiScene* scene, const std::string& directory, const std::string& atlasStem, SFE::MeshObject3D& rawModel, Armature& armature);

		static void readBonesData(std::vector<SFE::Vertex3D>& vertices, aiMesh* mesh, Armature& armature);
		static void finalizeArmature(const aiScene* scene, Armature& armature);
		static void readMaterialData(SFE::Material& material, aiMaterial* assimpMaterial, const std::string& directory, const std::string& atlasStem);
		static void readIndicesData(std::vector<unsigned>& vector, unsigned numFaces, aiFace* faces);
		static void readVerticesData(std::vector<SFE::Vertex3D>& vector, unsigned numVertices, aiMesh* aiMesh);

		static std::vector<Texture*> loadMaterialTextures(aiMaterial* mat, aiTextureType type, const std::string& directory);
	};
}
