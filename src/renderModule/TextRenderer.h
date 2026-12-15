#pragma once

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "windowsModule/Window.h"
#include "core/FileSystem.h"
#include "logsModule/logger.h"
#include "mathModule/Forward.h"
#include "mathModule/Utils.h"

#include <ft2build.h>

#include "assetsModule/FontBytes.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Engine.h"
#include "renderModule/DeviceLife.h"

#include FT_FREETYPE_H

namespace SFE::Render {
    struct GlyphInfo {
        Math::IVec2   size = {};      // Size of glyph
        Math::IVec2   bearing = {};   // Offset from baseline to left/top of glyph
        unsigned int advance = {};   // Horizontal offset to advance to next glyph
        std::pair<Math::Vec2, Math::Vec2>   texCoords = {}; //min max glyphCoords in atlas
    };

    struct Font {
    	inline static unsigned int atlasSize = 512;
        Math::Vec2 glyphSize; //max glyph W and H

        Font(std::string_view path, uint16_t fontSize = 16) {
            load(path, fontSize);
        }

        // The atlas and its sampler let go of.
        void clear();
        // The atlas made again from the font's file, as it was loaded (Render::DeviceLife).
        void remake() {
            const auto path = mFontPath;
            load(path, mFontSize);
        }

        const GlyphInfo& getGlyphData(char c) const {
            // A font whose file did not read has no glyphs: nothing, of no size.
            static const GlyphInfo none{};
            if (mGlyphs.empty()) {
                return none;
            }
            if (c >= mGlyphs.size()) {
                assert(false && "try to draw symbol which is not exists in font");
                return mGlyphs['?'];
            }
            return mGlyphs[c];
        }

        static Font loadFont(std::string_view path, uint16_t fontSize = 16) {
            return Font(path, fontSize);
        }

        void load(std::string_view path, uint16_t fontSize = 16) {
            FT_Library ft;
            if (FT_Init_FreeType(&ft)) {
                LogsModule::Logger::LOG_FATAL(false, "FREETYPE: Could not init FreeType Library");
                return;
            }

            FT_Face face;
            // Kept until the face is done with: FreeType reads the font from them as it draws.
            const auto bytes = Fonts::bytes(path);
            if (bytes.empty() || FT_New_Memory_Face(ft, reinterpret_cast<const FT_Byte*>(bytes.data()), static_cast<FT_Long>(bytes.size()), 0, &face)) {
                LogsModule::Logger::LOG_FATAL(false, "FREETYPE: Failed to load font %s", std::string(path).c_str());
                FT_Done_FreeType(ft);
                return;
            }

            if (!mFontPath.empty()) {
                clear();
                mGlyphs.clear();
            }

        	mFontPath = path;
            mFontSize = fontSize;

            FT_Set_Pixel_Sizes(face, 0, mFontSize);
            mAtlasHeight = calcAtlasHeight(face);
            // The glyphs laid out and drawn into the atlas's texels here, the atlas made of them on the device's thread.
            const auto pixels = loadGlyphsToAtlas(face);
            TextureDesc tDesc;
			tDesc.width = atlasSize;
			tDesc.height = mAtlasHeight;
			tDesc.format = TextureFormat::R8;
			tDesc.usage = TextureUsage::Sampled | TextureUsage::TransferDst;

			SamplerDesc samplerDesc;
			samplerDesc.minFilter = FilterMode::Linear;
			samplerDesc.magFilter = FilterMode::Linear;
			samplerDesc.addressU = AddressMode::ClampToEdge;
			samplerDesc.addressV = AddressMode::ClampToEdge;
			samplerDesc.compareOp = CompareOp::None;
            putOnDevice(tDesc, samplerDesc, pixels);

            FT_Done_Face(face);
            FT_Done_FreeType(ft);
        }

        TextureHandle getAtlasTex() const { return mAtlasTex; }
        SamplerHandle getAtlasTexSampler() const { return mAtlasSampler; }

    private:
        std::string mFontPath;

        TextureHandle mAtlasTex;
        SamplerHandle mAtlasSampler;
        uint16_t mFontSize = 0;

        unsigned int mAtlasHeight = 0;

        std::vector<GlyphInfo> mGlyphs;

        // The atlas and its sampler made of `pixels` on the device's thread (DeviceThread), whichever thread asks.
        void putOnDevice(const TextureDesc& desc, const SamplerDesc& samplerDesc, const std::vector<unsigned char>& pixels);

	    static int calcAtlasHeight(FT_Face face) {
            static int offset = 15;
            int x = 2, y = 2;//offsets for smooth glyphs

            FT_UInt index = 0;
            FT_ULong c = FT_Get_First_Char(face, &index);
            unsigned int rows = 0;

            while (index) {
                if (FT_Load_Char(face, c, FT_LOAD_RENDER)) {
                    continue;
                }

                if (x + face->glyph->bitmap.width + offset >= atlasSize) {
                    x = 0;
                    y += face->glyph->bitmap.rows + offset;
                    rows = 0;
                }

                rows = std::max(face->glyph->bitmap.rows + offset, rows);

                x += face->glyph->bitmap.width + offset;

                c = FT_Get_Next_Char(face, c, &index);
            }

            return y + rows;
        }

        // The glyphs laid out in the atlas (mGlyphs) and its texels, R8, atlasSize by mAtlasHeight.
        std::vector<unsigned char> loadGlyphsToAtlas(FT_Face face) {
            static int offset = 15;

            int x = 2, y = 2;
            if (mAtlasHeight < 1) {
                mAtlasHeight = 1;
            }
            std::vector<unsigned char> pixels(static_cast<size_t>(atlasSize) * mAtlasHeight, 0);

            FT_UInt index = 0;
            FT_ULong c = FT_Get_First_Char(face, &index);

            unsigned int rows = 0;
            while (index) {
                if (FT_Load_Char(face, c, FT_LOAD_RENDER)) {
                    continue;
                }

                if (x + face->glyph->bitmap.width + offset >= atlasSize) {
                    x = 2;
                    y += rows;
                    rows = 0;
                }
                rows = std::max(face->glyph->bitmap.rows + offset, rows);

                glyphSize.x = std::max(static_cast<float>(face->glyph->bitmap.width), glyphSize.x);
                glyphSize.y = std::max(static_cast<float>(face->glyph->bitmap.rows), glyphSize.y);

                const uint32_t gw = face->glyph->bitmap.width;
                const uint32_t gh = face->glyph->bitmap.rows;
                const unsigned char* src = face->glyph->bitmap.buffer;
                const int pitch = face->glyph->bitmap.pitch;
                if (src && gw > 0 && gh > 0 && pitch != 0 && y + gh <= mAtlasHeight && x + gw <= atlasSize) {
                    const int absPitch = pitch < 0 ? -pitch : pitch;
                    for (uint32_t row = 0; row < gh; ++row) {
                        const unsigned char* rowSrc = pitch < 0
                            ? src + static_cast<int>(gh - 1 - row) * absPitch
                            : src + static_cast<int>(row) * absPitch;
                        std::memcpy(pixels.data() + (y + row) * atlasSize + x, rowSrc, gw);
                    }
                }
                
                if (mGlyphs.size() <= c) {
                    mGlyphs.resize(c + 1);
                }

                mGlyphs[c] = GlyphInfo{
                    {face->glyph->bitmap.width, face->glyph->bitmap.rows},
                    {face->glyph->bitmap_left, face->glyph->bitmap_top},
                    static_cast<unsigned int>(face->glyph->advance.x),
                    {
                        Math::Vec2{static_cast<float>(x) / atlasSize,static_cast<float>(y) / mAtlasHeight},
                        Math::Vec2{static_cast<float>(x + face->glyph->bitmap.width) / atlasSize,static_cast<float>(y + face->glyph->bitmap.rows) / mAtlasHeight}
                    }
                };

                x += face->glyph->bitmap.width + offset;

                c = FT_Get_Next_Char(face, c, &index);
            }
            return pixels;
        }
    };

    class FontsRegistry : public Singleton<FontsRegistry> {
    public:
        Font* getFont(std::string_view path, uint16_t fontSize) {
            const auto it = mFonts.find({ std::string(path), fontSize });
	        if (it != mFonts.end()) {
                return &it->second;
	        }

            return &mFonts.insert({ {std::string(path), fontSize} , Font::loadFont(path, fontSize) }).first->second;
        }

        void deleteFont(std::string_view path, uint16_t fontSize) {
            const auto it = mFonts.find({ std::string(path), fontSize });
            if (it != mFonts.end()) {
                it->second.clear();
                mFonts.erase(it);
            }
        }

        // Joins the device's life: the atlases let go of with it and made again from their files.
        void init() override {
            mDeviceLife = { "fonts", DeviceLife::Layer::Assets, [this] {
                for (auto& [key, font] : mFonts) {
                    font.clear();
                }
            }, [this] {
                for (auto& [key, font] : mFonts) {
                    font.remake();
                }
            } };
        }

    protected:
        ~FontsRegistry() override {
            mDeviceLife = {};
            for (auto& [key, font] : mFonts) {
                font.clear();
            }

            mFonts.clear();
        }

    private:
        struct FontKey {
	        friend bool operator==(const FontKey& lhs, const FontKey& rhs) {
		        return lhs.path == rhs.path && lhs.fontSize == rhs.fontSize;
	        }

	        friend bool operator!=(const FontKey& lhs, const FontKey& rhs) {
		        return !(lhs == rhs);
	        }

	        std::string path;
            uint16_t fontSize;
        };


        struct KeyHasher {
            std::size_t operator()(const FontKey& s) const {
	            constexpr std::hash<std::string> hasher;
                return hasher(s.path + std::to_string(s.fontSize));
            }
        };

        std::unordered_map<FontKey, Font, KeyHasher> mFonts;
        DeviceLife::Membership mDeviceLife;
    };

	class TextRenderer : public Singleton<TextRenderer> {
	public:
        template <typename... Args>
        void renderText(CommandListHandle cmd, const Math::Vec2& pos, const Math::Vec2& pivot, float scale, Math::Vec3 color, Font* font, const char* msg, const Args&... args) {
            constexpr size_t count = sizeof...(args);
            if (count > 0) {
                msg = formatInternal(msg, args...);
            }
            auto size = calcTextSize(font, scale, msg);

            renderText(cmd, std::string(msg), pos.x + -pivot.x * size.x, pos.y + (1.f-pivot.y) * size.y, scale, color, font);
        }
        template <typename... Args>
        Math::Vec2 calcTextSize(Font* font, float scale, const char* msg, const Args&... args) {
            constexpr size_t count = sizeof...(args);
            if (count > 0) {
                msg = formatInternal(msg, args...);
            }

            return calcTextSize(std::string(msg), font, scale);
        }

        Math::Vec2 calcTextSize(std::string text, Font* font, float scale) const {
            float rowH = 0.f;
            float rowW = 0.f;

            Math::Vec2 res;
            for (int i = 0; i < text.size(); i++) {
                const auto& ch = font->getGlyphData(text[i]);
                if (text[i] == '\n') {
                    res.y += rowH;
                    res.x = std::max(res.x, rowW);;
                    rowH = 0.f;
                    rowW = 0.f;
                }
                const float w = ch.size.x * scale;
                const float h = ch.size.y * scale;
                rowH = std::max(h, rowH);
                rowW += (ch.advance >> 6) * scale;
            }

            res.y += rowH;
            res.x = std::max(res.x, rowW);;

            return res;
        }

        void renderText(CommandListHandle cmd, std::string text, float x, float y, float scale, Math::Vec3 color, Font* font) const {
            if (!textRenderPipeline || !font || !font->getAtlasTex() || text.empty()) {
                return;
            }
            const float semiW = Engine::instance()->getWindow()->getScreenData().width * 0.5f;
            const float semiH = Engine::instance()->getWindow()->getScreenData().height * 0.5f;

            y = Engine::instance()->getWindow()->getScreenData().height - y;

            int rowH = 0;
            float curX = x;
            // Each text's glyphs in a buffer of its own for this frame: every text drawn in one command list shared one
            // before, and the last written was what all of them drew.
            std::vector<float> glyphs;
            glyphs.reserve(text.size() * 24);
            for (int i = 0; i < text.size(); i++) {
                const auto& ch = font->getGlyphData(text[i]);
                if (text[i] == '\n') {
                    y -= font->glyphSize.y;
                    curX = x;
                    rowH = 0;
                    continue;
                }
                const float xpos = curX + ch.bearing.x * scale;
                const float ypos = y - (ch.size.y - ch.bearing.y) * scale;

                const float w = ch.size.x * scale;
                const float h = ch.size.y * scale;
                rowH = std::max(static_cast<int>(h), rowH);

                float startX = (xpos - semiW) / semiW;
                float startY = (ypos - semiH) / semiH;

                float endX = (xpos + w - semiW) / semiW;
                float endY = (ypos + h - semiH) / semiH;

                const float vertices[24] = {
                     startX,     endY,        ch.texCoords.first.x, ch.texCoords.first.y,
                     startX,     startY,      ch.texCoords.first.x, ch.texCoords.second.y,
                     endX,       startY,      ch.texCoords.second.x, ch.texCoords.second.y,


                     startX,    endY,       ch.texCoords.first.x, ch.texCoords.first.y,
                     endX,      startY,     ch.texCoords.second.x, ch.texCoords.second.y,
                     endX,      endY,       ch.texCoords.second.x, ch.texCoords.first.y,

                };

                glyphs.insert(glyphs.end(), std::begin(vertices), std::end(vertices));

                curX += (ch.advance >> 6) * scale;
            }
            if (glyphs.empty()) {
                return;
            }

			auto* rhi = Engine::instance()->rhi();
			const auto vbo = rhi->allocTransient(glyphs.size() * sizeof(float));
			if (!vbo) {
				return;
			}
			std::memcpy(vbo.data, glyphs.data(), glyphs.size() * sizeof(float));
			// And its font's atlas in a set of that font's own, for the same reason.
			auto& texSet = texSets[font];
			if (!texSet) {
				texSet = rhi->allocateDescriptorSet(texSetLayout);
			}
			rhi->updateDescriptorSets({ {
				.set = texSet,
				.binding = 24,
				
				.images = { { font->getAtlasTex(), font->getAtlasTexSampler() } }
			} });
			rhi->cmdBindPipeline(cmd, textRenderPipeline);
			rhi->cmdBindDescriptorSets(cmd, textRenderPipeline, 0, &texSet, 1);
			rhi->cmdBindVertexBuffer(cmd, 0, vbo.buffer, vbo.offset);
			rhi->cmdPushConstants(cmd, textRenderPipeline, ShaderStage::Fragment, &color, sizeof(Math::Vec3));
			rhi->cmdDraw(cmd, static_cast<uint32_t>(glyphs.size() / 4));
        }

		void bindRenderPass(RenderPassHandle rp) {
			createTextPipeline(rp);
		}

        void init() override {
			makeOnDevice();
			mDeviceLife = { "text", DeviceLife::Layer::Assets, [this] { letGoOfDevice(); }, [this] { makeOnDevice(); } };
        }
        inline static char msgBuf[2048];
        template <typename... Args>
        static const char* formatInternal(const char* msg, const Args&... args) {
            snprintf(msgBuf, 2048, msg, args...);
            return msgBuf;
        }
	protected:
        ~TextRenderer() override {
			mDeviceLife = {};
			if (Singleton<Engine>::isAlive() && Engine::instance()->rhi() && !DeviceLife::ended()) {
				letGoOfDevice();
			}
		}

	private:
		void makeOnDevice() {
			DescriptorSetLayoutDesc texLayoutDesc;
			texLayoutDesc.bindings.emplace_back(24, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
			texSetLayout = Engine::instance()->rhi()->createDescriptorSetLayout(texLayoutDesc);
			createTextPipeline({});
		}

		// Everything it made on the device let go of; the pass it draws in binds itself again as it is made (bindRenderPass).
		void letGoOfDevice() {
			auto* rhi = Engine::instance()->rhi();
			for (auto& [font, set] : texSets) {
				rhi->freeDescriptorSet(set);
			}
			texSets.clear();
			if (textRenderPipeline) {
				rhi->destroyGraphicsPipeline(textRenderPipeline);
			}
			for (auto* module : { &textVertex, &textFragment }) {
				if (*module) {
					rhi->destroyShaderModule(*module);
				}
				*module = {};
			}
			if (texSetLayout) {
				rhi->destroyDescriptorSetLayout(texSetLayout);
			}
			textRenderPipeline = {};
			texSetLayout = {};
		}

		void createTextPipeline(RenderPassHandle rp) {
			auto* rhi = Engine::instance()->rhi();
			if (textRenderPipeline) {
				rhi->destroyGraphicsPipeline(textRenderPipeline);
				textRenderPipeline = {};
			}

			VertexLayoutDesc layoutDesc;
			layoutDesc.bindings.push_back({ 0, 4 * sizeof(float), VertexInputRate::PerVertex });
			layoutDesc.attributes.push_back({0, 0, VertexFormat::Float4, 0, false });

			GraphicsPipelineDesc pipelineDesc;
			// Made once: the pipeline is made again with every pass it draws in, its modules are the same.
			if (!textVertex) {
				textVertex = rhi->loadShader(ShaderStage::Vertex, "shaders/text.vs");
				textFragment = rhi->loadShader(ShaderStage::Fragment, "shaders/text.fs");
			}
			pipelineDesc.shaders.vertex = textVertex;
			pipelineDesc.shaders.fragment = textFragment;
			pipelineDesc.layout = layoutDesc;
			pipelineDesc.topology = PrimitiveTopology::Triangles;
			pipelineDesc.cullMode = CullMode::None;
			pipelineDesc.frontFace = FrontFace::CounterClockWise;
			pipelineDesc.fillMode = PolygonFillMode::Fill;
			pipelineDesc.depthStencilState = { false, false, CompareOp::Less };
			pipelineDesc.blend = { true, BlendFactor::SrcAlpha, BlendFactor::OneMinusSrcAlpha };
			pipelineDesc.pushConstantSize = 16u;
			pipelineDesc.pushConstantStages = ShaderStage::Fragment;
			pipelineDesc.descriptorSetLayouts = { texSetLayout };
			pipelineDesc.renderPass = rp;
			textRenderPipeline = rhi->createGraphicsPipeline(pipelineDesc);
		}

		PipelineHandle textRenderPipeline;
		ShaderModuleHandle textVertex;
		ShaderModuleHandle textFragment;
		DescriptorSetLayoutHandle texSetLayout;
		mutable std::map<Font*, DescriptorSetHandle> texSets;   // a font's atlas, bound for its texts
		DeviceLife::Membership mDeviceLife;
	};
}

