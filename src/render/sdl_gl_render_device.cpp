// 文件：src/render/sdl_gl_render_device.cpp
// 作用：实现基于 SDL2 与 OpenGL 的渲染设备、窗口输入和 GPU 资源提交。
// 约定：GPU 对象只应在拥有图形上下文的线程创建、使用和销毁。
// 类型：实现文件。

#include "tinyengine/render/sdl_gl_render_device.h"
#include "gl_material_program_cache.h"
#include "gpu_cache_budget.h"
#include "render_shaders.h"
#include "sdl_window.h"

#include "tinyengine/platform/platform.h"
#include "tinyengine/render/builtin_shaders.h"
#include "tinyengine/render/shader_pipeline.h"
#include "tinyengine/text/glyph_atlas.h"
#include "tinyengine/ui/text_layout.h"
#include "tinyengine/vfx/particle_system.h"

#define SDL_MAIN_HANDLED
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif
#include "gl_deferred_targets.h"
#include <SDL.h>
#include <SDL_opengl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>

namespace tinyengine
{
namespace
{
Mat4 inversePerspective(const Mat4& projection)
{
    Mat4 inverseProjection{};
    inverseProjection.at(0, 0) = 1.0f / projection.at(0, 0);
    inverseProjection.at(1, 1) = 1.0f / projection.at(1, 1);
    inverseProjection.at(0, 3) = projection.at(0, 2) / projection.at(0, 0);
    inverseProjection.at(1, 3) = projection.at(1, 2) / projection.at(1, 1);
    inverseProjection.at(2, 3) = -1.0f;
    inverseProjection.at(3, 2) = 1.0f / projection.at(2, 3);
    inverseProjection.at(3, 3) = projection.at(2, 2) / projection.at(2, 3);
    return inverseProjection;
}

// Polygon rasterization is confined to geometry draws, including all early-return paths.
struct ScopedViewportWireframe
{
    bool enabled;
    explicit ScopedViewportWireframe(ViewportRenderMode mode) : enabled(mode == ViewportRenderMode::Wireframe)
    {
        if (enabled)
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    }
    ~ScopedViewportWireframe()
    {
        if (enabled)
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    }
};

// Perspective 与 LookAt 的解析逆矩阵，避免在 TAA 的每个像素里求逆。
Mat4 inverseCameraViewProjection(const FrameView& view)
{
    Mat4 inverseView = Mat4::identity();
    for (std::size_t row = 0; row < 3; ++row)
        for (std::size_t column = 0; column < 3; ++column)
            inverseView.at(row, column) = view.view.at(column, row);
    inverseView.at(0, 3) = view.cameraPosition.x;
    inverseView.at(1, 3) = view.cameraPosition.y;
    inverseView.at(2, 3) = view.cameraPosition.z;
    return inverseView * inversePerspective(view.projection);
}

template <typename T> bool loadGl(T& target, const char* name)
{
    target = reinterpret_cast<T>(SDL_GL_GetProcAddress(name));
    return target != nullptr;
}

constexpr const char* kVertexShaderSource = BuiltinRenderShaders::Vertex;
constexpr const char* kFragmentShaderSource = BuiltinRenderShaders::Fragment;

using namespace RenderShaders;

} // namespace

// OpenGL 细节隐藏在 PImpl 中，避免公开头文件暴露 SDL/OpenGL 类型并缩短上层重编译范围。
// 该对象与创建它的线程绑定；缓存中的 GLuint 只允许在上下文仍有效时销毁。
struct SdlGlRenderDevice::Impl
{
    using GenVertexArraysProc = void(APIENTRY*)(GLsizei, GLuint*);
    using BindVertexArrayProc = void(APIENTRY*)(GLuint);
    using DeleteVertexArraysProc = void(APIENTRY*)(GLsizei, const GLuint*);
    using GenBuffersProc = void(APIENTRY*)(GLsizei, GLuint*);
    using BindBufferProc = void(APIENTRY*)(GLenum, GLuint);
    using BufferDataProc = void(APIENTRY*)(GLenum, GLsizeiptr, const void*, GLenum);
    using DeleteBuffersProc = void(APIENTRY*)(GLsizei, const GLuint*);
    using VertexAttribPointerProc = void(APIENTRY*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
    using EnableVertexAttribArrayProc = void(APIENTRY*)(GLuint);
    using VertexAttribDivisorProc = void(APIENTRY*)(GLuint, GLuint);
    using DrawElementsInstancedProc = void(APIENTRY*)(GLenum, GLsizei, GLenum, const void*, GLsizei);
    using DrawArraysInstancedProc = void(APIENTRY*)(GLenum, GLint, GLsizei, GLsizei);
    using DrawElementsIndirectProc = void(APIENTRY*)(GLenum, GLenum, const void*);
    using DispatchComputeProc = void(APIENTRY*)(GLuint, GLuint, GLuint);
    using BindBufferBaseProc = void(APIENTRY*)(GLenum, GLuint, GLuint);
    using MemoryBarrierProc = void(APIENTRY*)(GLbitfield);
    using CreateShaderProc = GLuint(APIENTRY*)(GLenum);
    using ShaderSourceProc = void(APIENTRY*)(GLuint, GLsizei, const GLchar* const*, const GLint*);
    using CompileShaderProc = void(APIENTRY*)(GLuint);
    using GetShaderivProc = void(APIENTRY*)(GLuint, GLenum, GLint*);
    using GetShaderInfoLogProc = void(APIENTRY*)(GLuint, GLsizei, GLsizei*, GLchar*);
    using DeleteShaderProc = void(APIENTRY*)(GLuint);
    using CreateProgramProc = GLuint(APIENTRY*)();
    using AttachShaderProc = void(APIENTRY*)(GLuint, GLuint);
    using LinkProgramProc = void(APIENTRY*)(GLuint);
    using GetProgramivProc = void(APIENTRY*)(GLuint, GLenum, GLint*);
    using GetProgramInfoLogProc = void(APIENTRY*)(GLuint, GLsizei, GLsizei*, GLchar*);
    using DeleteProgramProc = void(APIENTRY*)(GLuint);
    using UseProgramProc = void(APIENTRY*)(GLuint);
    using GetUniformLocationProc = GLint(APIENTRY*)(GLuint, const GLchar*);
    using UniformMatrix4fvProc = void(APIENTRY*)(GLint, GLsizei, GLboolean, const GLfloat*);
    using Uniform4fProc = void(APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    using Uniform3fProc = void(APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat);
    using Uniform3iProc = void(APIENTRY*)(GLint, GLint, GLint, GLint);
    using Uniform2fProc = void(APIENTRY*)(GLint, GLfloat, GLfloat);
    using Uniform1fProc = void(APIENTRY*)(GLint, GLfloat);
    using Uniform1iProc = void(APIENTRY*)(GLint, GLint);
    using Uniform1uiProc = void(APIENTRY*)(GLint, GLuint);
    using ActiveTextureProc = void(APIENTRY*)(GLenum);
    using GenerateMipmapProc = void(APIENTRY*)(GLenum);
    using CompressedTexImage2DProc = void(APIENTRY*)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei,
                                                     const void*);
    using GenFramebuffersProc = void(APIENTRY*)(GLsizei, GLuint*);
    using BindFramebufferProc = void(APIENTRY*)(GLenum, GLuint);
    using DeleteFramebuffersProc = void(APIENTRY*)(GLsizei, const GLuint*);
    using FramebufferTexture2DProc = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
    using CheckFramebufferStatusProc = GLenum(APIENTRY*)(GLenum);
    using DrawBuffersProc = void(APIENTRY*)(GLsizei, const GLenum*);
    using TexBufferProc = void(APIENTRY*)(GLenum, GLenum, GLuint);
    using GenQueriesProc = void(APIENTRY*)(GLsizei, GLuint*);
    using DeleteQueriesProc = void(APIENTRY*)(GLsizei, const GLuint*);
    using BeginQueryProc = void(APIENTRY*)(GLenum, GLuint);
    using EndQueryProc = void(APIENTRY*)(GLenum);
    using GetQueryObjectivProc = void(APIENTRY*)(GLuint, GLenum, GLint*);
    using GetQueryObjectui64vProc = void(APIENTRY*)(GLuint, GLenum, GLuint64*);

    SdlWindow platform;
    SDL_Window* window = nullptr;
    SDL_GLContext context = nullptr;
    FrameView view;
    std::unique_ptr<GlMaterialProgramCache> materialPrograms;
    GlDeferredTargets deferred;
    GLuint deferredProgram = 0;
    GLuint program = 0, shadowProgram = 0, skyProgram = 0, toneProgram = 0, presentProgram = 0, hzbProgram = 0,
           gtaoProgram = 0, gtaoFilterProgram = 0, bloomProgram = 0, taaProgram = 0, gpuCullProgram = 0, uiProgram = 0,
           particleProgram = 0, gpuParticleProgram = 0, retroProgram = 0, fullScreenVao = 0, particleInstanceBuffer = 0;
    GLuint uiVao = 0, uiVertexBuffer = 0, uiIndexBuffer = 0;
    GlyphAtlas glyphAtlas;
    std::vector<GLuint> fontTextures;
    std::vector<std::uint64_t> fontPageRevisions;
    std::uint64_t fontGeneration = 0;
    GLuint sceneFramebuffer = 0, toneFramebuffer = 0, postFramebuffer = 0, sceneHdrColor = 0, sceneColor = 0,
           sceneDepth = 0, sceneVelocity = 0, sceneAmbient = 0, historyHdrColor = 0, gtaoTexture = 0,
           gtaoRawTexture = 0, retroTexture = 0, retroFramebuffer = 0;
    std::vector<GLuint> hzbTextures;
    bool hzbReady = false;
    std::array<GLuint, 5> bloomTextures{};
    std::array<GLuint, 2> taaTextures{};
    std::array<GLuint, 2> taaDepthTextures{};
    int temporalTextureIndex = 0;
    Vec2 historyJitter{};
    std::array<GLuint, FrameView::kMaxShadowCascades> shadowFramebuffers{}, shadowDepths{};
    int shadowResolution = FrameView::kShadowMapResolution;
    std::size_t activeShadowCascade = 0;
    float exposure = 1.0f;
    bool fxaaEnabled = true;
    bool bloomEnabled = true, gtaoEnabled = true, taaEnabled = true, historyValid = false;
    // 像素化通道默认关闭：只有项目显式请求时才在渲染图里追加该 pass。
    bool retroEnabled = false;
    float retroBlockSize = 3.0f;
    float retroColorLevels = 32.0f;
    bool indirectDrawSupported = false;
    bool computeCullingSupported = false;
    float maximumAnisotropy = 1.0f;
    GLuint timerQueries[2]{};
    bool timerIssued[2]{};
    int timerIndex = 0;
    bool timerActive = false;
    float lastGpuFrameMilliseconds = 0.0f;
    int sceneWidth = 0, sceneHeight = 0;
    bool sceneTargetEnabled = false;
    bool presentSceneToWindow = true;
    GLint mvpLocation = -1, modelLocation = -1, previousModelLocation = -1, viewProjectionLocation = -1,
          previousViewProjectionLocation = -1, viewLocation = -1, instancedLocation = -1, baseColorLocation = -1;
    std::array<GLint, FrameView::kMaxShadowCascades> shadowViewProjectionLocations{}, shadowCascadeSplitLocations{},
        shadowMapLocations{};
    GLint bonesLocation = -1;
    GLint metallicLocation = -1, roughnessLocation = -1, emissiveLocation = -1, cameraPositionLocation = -1;
    GLint textureLocation = -1, hasTextureLocation = -1;
    GLint lightCountLocation = -1;
    GLint lightDataLocation = -1, clusterDataLocation = -1, clusterDimensionsLocation = -1,
          clusterDepthRangeLocation = -1, clusterViewportLocation = -1;
    GLuint lightDataBuffer = 0, lightDataTexture = 0, clusterDataBuffer = 0, clusterDataTexture = 0;
    GLint normalTextureLocation = -1, hasNormalTextureLocation = -1, metallicTextureLocation = -1,
          hasMetallicTextureLocation = -1;
    GLint roughnessTextureLocation = -1, hasRoughnessTextureLocation = -1, aoTextureLocation = -1,
          hasAoTextureLocation = -1;
    GLint emissiveTextureLocation = -1, hasEmissiveTextureLocation = -1;
    GLint packedTextureLocation = -1, hasPackedTextureLocation = -1, packedLayoutRmaLocation = -1;
    GLint environmentIrradianceLocation = -1, environmentPrefilterLocation = -1, environmentBrdfLocation = -1,
          hasEnvironmentLocation = -1;
    GLint shadowMvpLocation = -1, shadowLightViewProjectionLocation = -1, shadowInstancedLocation = -1,
          shadowAlphaTextureLocation = -1, shadowHasAlphaTextureLocation = -1, shadowOpacityLocation = -1;
    GLint skyProjectionLocation = -1, skyViewLocation = -1, skyEnvironmentLocation = -1;
    GLint exposureLocation = -1, inverseResolutionLocation = -1, fxaaEnabledLocation = -1;
    GLint hzbSourceLocation = -1, hzbSourceTexelLocation = -1;
    GLint gtaoDepthLocation = -1, gtaoInverseResolutionLocation = -1, gtaoInverseProjectionLocation = -1;
    GLint gtaoFilterSourceLocation = -1, gtaoFilterDepthLocation = -1, gtaoFilterInverseProjectionLocation = -1;
    GLint bloomSourceLocation = -1, bloomSourceTexelLocation = -1, bloomExtractLocation = -1;
    GLint taaSceneLocation = -1, taaVelocityLocation = -1, taaHistoryLocation = -1, taaGtaoLocation = -1,
          taaInverseResolutionLocation = -1, taaJitterDeltaLocation = -1, taaHistoryValidLocation = -1,
          taaEnabledLocation = -1;
    GLint taaDepthLocation = -1, taaHistoryDepthLocation = -1, taaReprojectDepthLocation = -1,
          taaDepthRangeLocation = -1;
    GLint taaAmbientLocation = -1;
    std::array<GLint, 5> taaBloomLocations{};
    GLint toneResolvedLocation = -1;
    GLint presentSceneColorLocation = -1;
    GLint retroSourceLocation = -1, retroResolutionLocation = -1, retroBlockLocation = -1, retroLevelsLocation = -1;
    GLint gpuCullPreviousViewProjectionLocation = -1, gpuCullInputCountLocation = -1, gpuCullHzbValidLocation = -1,
          gpuCullHzbCountLocation = -1;
    std::array<GLint, 12> gpuCullHzbLocations{};
    GLint uiViewportLocation = -1, uiColorLocation = -1, uiTextureLocation = -1, uiHasTextureLocation = -1;
    GLint particleViewLocation = -1, particleProjectionLocation = -1, particlePositionLocation = -1,
          particleSizeLocation = -1, particleColorLocation = -1, particleTextureLocation = -1,
          particleHasTextureLocation = -1, particleJitterVelocityLocation = -1;
    GLint gpuParticleViewLocation = -1, gpuParticleProjectionLocation = -1, gpuEmitterPositionLocation = -1,
          gpuEmitterGravityLocation = -1, gpuEmitterStartColorLocation = -1, gpuEmitterEndColorLocation = -1,
          gpuEmitterParamsLocation = -1, gpuEmitterFlipbookLocation = -1, gpuEmitterTimeLocation = -1,
          gpuEmitterCapacityLocation = -1, gpuEmitterFpsLocation = -1, gpuParticleTextureLocation = -1,
          gpuParticleHasTextureLocation = -1, gpuParticleJitterVelocityLocation = -1;
    FileWatcher vertexShaderWatcher, fragmentShaderWatcher;
    std::unordered_map<std::string, FileWatcher> shaderDependencyWatchers;
    std::unordered_map<std::string, bool> shaderDependencyPresence;
    std::filesystem::path vertexShaderPath{"assets/shaders/default.vert"},
        fragmentShaderPath{"assets/shaders/default.frag"};
    std::string lastShaderError;

    GenVertexArraysProc GenVertexArrays = nullptr;
    BindVertexArrayProc BindVertexArray = nullptr;
    DeleteVertexArraysProc DeleteVertexArrays = nullptr;
    GenBuffersProc GenBuffers = nullptr;
    BindBufferProc BindBuffer = nullptr;
    BufferDataProc BufferData = nullptr;
    DeleteBuffersProc DeleteBuffers = nullptr;
    VertexAttribPointerProc VertexAttribPointer = nullptr;
    EnableVertexAttribArrayProc EnableVertexAttribArray = nullptr;
    VertexAttribDivisorProc VertexAttribDivisor = nullptr;
    DrawElementsInstancedProc DrawElementsInstanced = nullptr;
    DrawArraysInstancedProc DrawArraysInstanced = nullptr;
    DrawElementsIndirectProc DrawElementsIndirect = nullptr;
    DispatchComputeProc DispatchCompute = nullptr;
    BindBufferBaseProc BindBufferBase = nullptr;
    MemoryBarrierProc MemoryBarrier = nullptr;
    CreateShaderProc CreateShader = nullptr;
    ShaderSourceProc ShaderSource = nullptr;
    CompileShaderProc CompileShader = nullptr;
    GetShaderivProc GetShaderiv = nullptr;
    GetShaderInfoLogProc GetShaderInfoLog = nullptr;
    DeleteShaderProc DeleteShader = nullptr;
    CreateProgramProc CreateProgram = nullptr;
    AttachShaderProc AttachShader = nullptr;
    LinkProgramProc LinkProgram = nullptr;
    GetProgramivProc GetProgramiv = nullptr;
    GetProgramInfoLogProc GetProgramInfoLog = nullptr;
    DeleteProgramProc DeleteProgram = nullptr;
    UseProgramProc UseProgram = nullptr;
    GetUniformLocationProc GetUniformLocation = nullptr;
    UniformMatrix4fvProc UniformMatrix4fv = nullptr;
    Uniform4fProc Uniform4f = nullptr;
    Uniform3fProc Uniform3f = nullptr;
    Uniform3iProc Uniform3i = nullptr;
    Uniform2fProc Uniform2f = nullptr;
    Uniform1fProc Uniform1f = nullptr;
    Uniform1iProc Uniform1i = nullptr;
    Uniform1uiProc Uniform1ui = nullptr;
    ActiveTextureProc ActiveTexture = nullptr;
    GenerateMipmapProc GenerateMipmap = nullptr;
    CompressedTexImage2DProc CompressedTexImage2D = nullptr;
    GenFramebuffersProc GenFramebuffers = nullptr;
    BindFramebufferProc BindFramebuffer = nullptr;
    DeleteFramebuffersProc DeleteFramebuffers = nullptr;
    FramebufferTexture2DProc FramebufferTexture2D = nullptr;
    CheckFramebufferStatusProc CheckFramebufferStatus = nullptr;
    DrawBuffersProc DrawBuffers = nullptr;
    TexBufferProc TexBuffer = nullptr;
    GenQueriesProc GenQueries = nullptr;
    DeleteQueriesProc DeleteQueries = nullptr;
    BeginQueryProc BeginQuery = nullptr;
    EndQueryProc EndQuery = nullptr;
    GetQueryObjectivProc GetQueryObjectiv = nullptr;
    GetQueryObjectui64vProc GetQueryObjectui64v = nullptr;

    struct GpuMesh
    {
        GLuint vao = 0, vertexBuffer = 0, indexBuffer = 0, instanceBuffer = 0, previousInstanceBuffer = 0,
               indirectBuffer = 0, cullInputBuffer = 0;
        GLsizei indexCount = 0;
        std::size_t byteSize = 0;
        std::weak_ptr<MeshResource> owner;
        std::uint64_t lastUse = 0;
    };
    struct GpuTexture
    {
        GLuint id = 0;
        std::size_t byteSize = 0;
        std::weak_ptr<TextureResource> owner;
        std::uint64_t lastUse = 0;
    };
    struct UiVertex
    {
        Vec2 position;
        Vec2 uv;
    };
    GpuCache<GpuMesh> meshes;
    GpuCache<GpuTexture> textures;
    std::uint64_t cacheAccess = 0, submittedDraws = 0;
    bool trimPending = false;
    bool frameAwaitingPresent = false;
    std::unordered_map<std::string, std::shared_ptr<TextureResource>> uiTextureResources;
    std::size_t gpuMemoryBudget = 512ull * 1024ull * 1024ull;

    std::size_t getResidentBytes() const
    {
        std::size_t total = 0;
        for (const auto& pair : meshes)
            total += pair.second.byteSize;
        for (const auto& pair : textures)
            total += pair.second.byteSize;
        return total;
    }

    void trimCaches(bool flush)
    {
        const auto releaseMesh = [&](const GpuMesh& mesh)
        {
            const GLuint buffers[]{mesh.vertexBuffer, mesh.indexBuffer, mesh.instanceBuffer,
                                   mesh.previousInstanceBuffer, mesh.indirectBuffer, mesh.cullInputBuffer};
            DeleteBuffers(6, buffers);
            DeleteVertexArrays(1, &mesh.vao);
        };
        trimGpuCaches(meshes, textures, gpuMemoryBudget, flush, releaseMesh,
                      [](const GpuTexture& texture) { glDeleteTextures(1, &texture.id); });
        if (flush)
            uiTextureResources.clear();
        trimPending = false;
        frameAwaitingPresent = false;
    }

    void retireOffscreenFrame()
    {
        // 上一帧没有交换窗口缓冲。下一帧第一次绘制前补做回收，避免在阴影与主场景之间清缓存。
        if (frameAwaitingPresent)
            trimCaches(trimPending);
    }

    bool loadFunctions()
    {
        const bool required =
            loadGl(GenVertexArrays, "glGenVertexArrays") && loadGl(BindVertexArray, "glBindVertexArray") &&
            loadGl(DeleteVertexArrays, "glDeleteVertexArrays") && loadGl(GenBuffers, "glGenBuffers") &&
            loadGl(BindBuffer, "glBindBuffer") && loadGl(BufferData, "glBufferData") &&
            loadGl(DeleteBuffers, "glDeleteBuffers") && loadGl(VertexAttribPointer, "glVertexAttribPointer") &&
            loadGl(EnableVertexAttribArray, "glEnableVertexAttribArray") &&
            loadGl(VertexAttribDivisor, "glVertexAttribDivisor") &&
            loadGl(DrawElementsInstanced, "glDrawElementsInstanced") &&
            loadGl(DrawArraysInstanced, "glDrawArraysInstanced") && loadGl(CreateShader, "glCreateShader") &&
            loadGl(ShaderSource, "glShaderSource") && loadGl(CompileShader, "glCompileShader") &&
            loadGl(GetShaderiv, "glGetShaderiv") && loadGl(GetShaderInfoLog, "glGetShaderInfoLog") &&
            loadGl(DeleteShader, "glDeleteShader") && loadGl(CreateProgram, "glCreateProgram") &&
            loadGl(AttachShader, "glAttachShader") && loadGl(LinkProgram, "glLinkProgram") &&
            loadGl(GetProgramiv, "glGetProgramiv") && loadGl(GetProgramInfoLog, "glGetProgramInfoLog") &&
            loadGl(DeleteProgram, "glDeleteProgram") && loadGl(UseProgram, "glUseProgram") &&
            loadGl(GetUniformLocation, "glGetUniformLocation") && loadGl(UniformMatrix4fv, "glUniformMatrix4fv") &&
            loadGl(Uniform4f, "glUniform4f") && loadGl(Uniform3f, "glUniform3f") && loadGl(Uniform2f, "glUniform2f") &&
            loadGl(Uniform3i, "glUniform3i") && loadGl(Uniform1f, "glUniform1f") && loadGl(Uniform1i, "glUniform1i") &&
            loadGl(ActiveTexture, "glActiveTexture") && loadGl(GenerateMipmap, "glGenerateMipmap") &&
            loadGl(CompressedTexImage2D, "glCompressedTexImage2D") && loadGl(GenFramebuffers, "glGenFramebuffers") &&
            loadGl(BindFramebuffer, "glBindFramebuffer") && loadGl(DeleteFramebuffers, "glDeleteFramebuffers") &&
            loadGl(FramebufferTexture2D, "glFramebufferTexture2D") &&
            loadGl(CheckFramebufferStatus, "glCheckFramebufferStatus") && loadGl(DrawBuffers, "glDrawBuffers") &&
            loadGl(TexBuffer, "glTexBuffer") && loadGl(GenQueries, "glGenQueries") &&
            loadGl(DeleteQueries, "glDeleteQueries") && loadGl(BeginQuery, "glBeginQuery") &&
            loadGl(EndQuery, "glEndQuery") && loadGl(GetQueryObjectiv, "glGetQueryObjectiv") &&
            loadGl(GetQueryObjectui64v, "glGetQueryObjectui64v");
        indirectDrawSupported = loadGl(DrawElementsIndirect, "glDrawElementsIndirect");
        computeCullingSupported = indirectDrawSupported && loadGl(DispatchCompute, "glDispatchCompute") &&
                                  loadGl(BindBufferBase, "glBindBufferBase") &&
                                  loadGl(MemoryBarrier, "glMemoryBarrier") && loadGl(Uniform1ui, "glUniform1ui");
        return required;
    }

    void destroySceneTarget()
    {
        deferred.destroy(*this);
        if (sceneHdrColor)
            glDeleteTextures(1, &sceneHdrColor);
        if (sceneAmbient)
            glDeleteTextures(1, &sceneAmbient);
        if (sceneColor)
            glDeleteTextures(1, &sceneColor);
        if (sceneDepth)
            glDeleteTextures(1, &sceneDepth);
        if (sceneVelocity)
            glDeleteTextures(1, &sceneVelocity);
        if (historyHdrColor)
            glDeleteTextures(1, &historyHdrColor);
        if (gtaoTexture)
            glDeleteTextures(1, &gtaoTexture);
        if (gtaoRawTexture)
            glDeleteTextures(1, &gtaoRawTexture);
        if (retroTexture)
            glDeleteTextures(1, &retroTexture);
        for (const GLuint texture : hzbTextures)
            if (texture)
                glDeleteTextures(1, &texture);
        hzbTextures.clear();
        hzbReady = false;
        for (GLuint& texture : bloomTextures)
        {
            if (texture)
                glDeleteTextures(1, &texture);
            texture = 0;
        }
        for (GLuint& texture : taaTextures)
        {
            if (texture)
                glDeleteTextures(1, &texture);
            texture = 0;
        }
        for (GLuint& texture : taaDepthTextures)
        {
            if (texture)
                glDeleteTextures(1, &texture);
            texture = 0;
        }
        if (sceneFramebuffer)
            DeleteFramebuffers(1, &sceneFramebuffer);
        if (toneFramebuffer)
            DeleteFramebuffers(1, &toneFramebuffer);
        if (postFramebuffer)
            DeleteFramebuffers(1, &postFramebuffer);
        if (retroFramebuffer)
            DeleteFramebuffers(1, &retroFramebuffer);
        sceneHdrColor = sceneColor = sceneDepth = sceneVelocity = sceneAmbient = historyHdrColor = gtaoTexture =
            gtaoRawTexture = retroTexture = sceneFramebuffer = toneFramebuffer = postFramebuffer = retroFramebuffer = 0;
        historyValid = false;
        temporalTextureIndex = 0;
        sceneWidth = sceneHeight = 0;
    }

    static void createTexture(GLuint& texture, GLint internalFormat, int textureWidth, int textureHeight,
                              GLenum format, GLenum type, GLint filter)
    {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, textureWidth, textureHeight, 0, format, type, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    bool createSceneTarget(const int width, const int height)
    {
        if (width < 1 || height < 1)
            return false;
        destroySceneTarget();
        GenFramebuffers(1, &sceneFramebuffer);
        BindFramebuffer(GL_FRAMEBUFFER, sceneFramebuffer);
        glGenTextures(1, &sceneHdrColor);
        glBindTexture(GL_TEXTURE_2D, sceneHdrColor);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneHdrColor, 0);
        glGenTextures(1, &sceneDepth);
        glBindTexture(GL_TEXTURE_2D, sceneDepth);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, width, height, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT,
                     nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sceneDepth, 0);
        glGenTextures(1, &sceneVelocity);
        glBindTexture(GL_TEXTURE_2D, sceneVelocity);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x822F, width, height, 0, 0x8227, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        FramebufferTexture2D(GL_FRAMEBUFFER, 0x8CE1, GL_TEXTURE_2D, sceneVelocity, 0);
        glGenTextures(1, &sceneAmbient);
        glBindTexture(GL_TEXTURE_2D, sceneAmbient);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        FramebufferTexture2D(GL_FRAMEBUFFER, 0x8CE2, GL_TEXTURE_2D, sceneAmbient, 0);
        const GLenum sceneAttachments[] = {GL_COLOR_ATTACHMENT0, 0x8CE1, 0x8CE2};
        DrawBuffers(3, sceneAttachments);
        bool complete = CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        GenFramebuffers(1, &toneFramebuffer);
        BindFramebuffer(GL_FRAMEBUFFER, toneFramebuffer);
        glGenTextures(1, &sceneColor);
        glBindTexture(GL_TEXTURE_2D, sceneColor);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneColor, 0);
        complete = complete && CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        // 像素化输出目标：与 sceneColor 同尺寸同格式，present 时按开关二选一。
        GenFramebuffers(1, &retroFramebuffer);
        BindFramebuffer(GL_FRAMEBUFFER, retroFramebuffer);
        glGenTextures(1, &retroTexture);
        glBindTexture(GL_TEXTURE_2D, retroTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, retroTexture, 0);
        complete = complete && CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        GenFramebuffers(1, &postFramebuffer);
        int hzbWidth = std::max(1, (width + 1) / 2), hzbHeight = std::max(1, (height + 1) / 2);
        while (true)
        {
            GLuint texture = 0;
            createTexture(texture, 0x822E, hzbWidth, hzbHeight, GL_RED, GL_FLOAT, GL_NEAREST);
            hzbTextures.push_back(texture);
            if (hzbWidth == 1 && hzbHeight == 1)
                break;
            hzbWidth = std::max(1, (hzbWidth + 1) / 2);
            hzbHeight = std::max(1, (hzbHeight + 1) / 2);
        }
        createTexture(gtaoTexture, 0x822D, std::max(1, width / 2), std::max(1, height / 2), GL_RED, GL_FLOAT,
                      GL_LINEAR);
        int bloomWidth = std::max(1, width / 2), bloomHeight = std::max(1, height / 2);
        for (GLuint& texture : bloomTextures)
        {
            createTexture(texture, GL_RGBA16F, bloomWidth, bloomHeight, GL_RGBA, GL_FLOAT, GL_LINEAR);
            bloomWidth = std::max(1, bloomWidth / 2);
            bloomHeight = std::max(1, bloomHeight / 2);
        }
        for (GLuint& texture : taaTextures)
            createTexture(texture, GL_RGBA16F, width, height, GL_RGBA, GL_FLOAT, GL_LINEAR);
        for (GLuint& texture : taaDepthTextures)
            createTexture(texture, 0x822E, width, height, GL_RED, GL_FLOAT, GL_NEAREST);
        BindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!complete)
        {
            destroySceneTarget();
            return false;
        }
        sceneWidth = width;
        sceneHeight = height;
        if (!deferred.create(*this, width, height, sceneDepth, sceneVelocity, sceneHdrColor, sceneAmbient))
            SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Deferred targets unavailable; using Forward+");
        return true;
    }

    void destroyShadowTarget()
    {
        for (std::size_t index = 0; index < FrameView::kMaxShadowCascades; ++index)
        {
            if (shadowDepths[index])
                glDeleteTextures(1, &shadowDepths[index]);
            if (shadowFramebuffers[index])
                DeleteFramebuffers(1, &shadowFramebuffers[index]);
            shadowDepths[index] = shadowFramebuffers[index] = 0;
        }
    }

    bool createShadowTarget()
    {
        destroyShadowTarget();
        bool complete = true;
        for (std::size_t index = 0; index < FrameView::kMaxShadowCascades; ++index)
        {
            GenFramebuffers(1, &shadowFramebuffers[index]);
            BindFramebuffer(GL_FRAMEBUFFER, shadowFramebuffers[index]);
            glGenTextures(1, &shadowDepths[index]);
            glBindTexture(GL_TEXTURE_2D, shadowDepths[index]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, shadowResolution, shadowResolution, 0,
                         GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
            const GLfloat border[] = {1.0f, 1.0f, 1.0f, 1.0f};
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
            FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowDepths[index], 0);
            glDrawBuffer(GL_NONE);
            glReadBuffer(GL_NONE);
            complete = complete && CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        BindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!complete)
            destroyShadowTarget();
        return complete;
    }

    GLuint compile(const GLenum type, const char* source)
    {
        const GLuint shader = CreateShader(type);
        ShaderSource(shader, 1, &source, nullptr);
        CompileShader(shader);
        GLint success = GL_FALSE;
        GetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (success == GL_TRUE)
            return shader;
        GLchar log[4096]{};
        GetShaderInfoLog(shader, sizeof(log), nullptr, log);
        lastShaderError = log;
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "Shader compilation failed: %s", log);
        DeleteShader(shader);
        return 0;
    }

    GLuint createLinkedProgram(const char* vertexSource, const char* fragmentSource)
    {
        const GLuint vertex = compile(GL_VERTEX_SHADER, vertexSource);
        const GLuint fragment = compile(GL_FRAGMENT_SHADER, fragmentSource);
        if (!vertex || !fragment)
        {
            if (vertex)
                DeleteShader(vertex);
            if (fragment)
                DeleteShader(fragment);
            return 0;
        }
        const GLuint candidate = CreateProgram();
        AttachShader(candidate, vertex);
        AttachShader(candidate, fragment);
        LinkProgram(candidate);
        DeleteShader(vertex);
        DeleteShader(fragment);
        GLint success = GL_FALSE;
        GetProgramiv(candidate, GL_LINK_STATUS, &success);
        if (success != GL_TRUE)
        {
            GLchar log[4096]{};
            GetProgramInfoLog(candidate, sizeof(log), nullptr, log);
            lastShaderError = log;
            SDL_LogError(SDL_LOG_CATEGORY_RENDER, "Program link failed: %s", log);
            DeleteProgram(candidate);
            return 0;
        }
        return candidate;
    }

    GLuint createComputeProgram(const char* source)
    {
        const GLuint shader = compile(0x91B9, source);
        if (!shader)
            return 0;
        const GLuint candidate = CreateProgram();
        AttachShader(candidate, shader);
        LinkProgram(candidate);
        DeleteShader(shader);
        GLint success = GL_FALSE;
        GetProgramiv(candidate, GL_LINK_STATUS, &success);
        if (success == GL_TRUE)
            return candidate;
        GLchar log[4096]{};
        GetProgramInfoLog(candidate, sizeof(log), nullptr, log);
        lastShaderError = log;
        DeleteProgram(candidate);
        return 0;
    }

    bool createDefaultProgram(const char* vertexSource = kVertexShaderSource,
                              const char* fragmentSource = kFragmentShaderSource, GLuint validatedProgram = 0)
    {
        const GLuint candidate =
            validatedProgram ? validatedProgram : createLinkedProgram(vertexSource, fragmentSource);
        if (!candidate)
            return false;
        if (program)
            DeleteProgram(program);
        program = candidate;
        lastShaderError.clear();
        mvpLocation = GetUniformLocation(program, "uMvp");
        bonesLocation = GetUniformLocation(program, "uBones");
        modelLocation = GetUniformLocation(program, "uModel");
        previousModelLocation = GetUniformLocation(program, "uPreviousModel");
        viewProjectionLocation = GetUniformLocation(program, "uViewProjection");
        previousViewProjectionLocation = GetUniformLocation(program, "uPreviousViewProjection");
        viewLocation = GetUniformLocation(program, "uView");
        instancedLocation = GetUniformLocation(program, "uInstanced");
        for (std::size_t index = 0; index < FrameView::kMaxShadowCascades; ++index)
        {
            const std::string suffix = "[" + std::to_string(index) + "]";
            shadowViewProjectionLocations[index] =
                GetUniformLocation(program, ("uShadowViewProjections" + suffix).c_str());
            shadowCascadeSplitLocations[index] = GetUniformLocation(program, ("uShadowCascadeSplits" + suffix).c_str());
            shadowMapLocations[index] = GetUniformLocation(program, ("uShadowMaps" + suffix).c_str());
        }
        baseColorLocation = GetUniformLocation(program, "uBaseColor");
        lightCountLocation = GetUniformLocation(program, "uLightCount");
        lightDataLocation = GetUniformLocation(program, "uLightData");
        clusterDataLocation = GetUniformLocation(program, "uClusterData");
        clusterDimensionsLocation = GetUniformLocation(program, "uClusterDimensions");
        clusterDepthRangeLocation = GetUniformLocation(program, "uClusterDepthRange");
        clusterViewportLocation = GetUniformLocation(program, "uViewportSize");
        metallicLocation = GetUniformLocation(program, "uMetallic");
        roughnessLocation = GetUniformLocation(program, "uRoughness");
        emissiveLocation = GetUniformLocation(program, "uEmissive");
        cameraPositionLocation = GetUniformLocation(program, "uCameraPosition");
        textureLocation = GetUniformLocation(program, "uTexture");
        hasTextureLocation = GetUniformLocation(program, "uHasTexture");
        normalTextureLocation = GetUniformLocation(program, "uNormalTexture");
        hasNormalTextureLocation = GetUniformLocation(program, "uHasNormalTexture");
        metallicTextureLocation = GetUniformLocation(program, "uMetallicTexture");
        hasMetallicTextureLocation = GetUniformLocation(program, "uHasMetallicTexture");
        roughnessTextureLocation = GetUniformLocation(program, "uRoughnessTexture");
        hasRoughnessTextureLocation = GetUniformLocation(program, "uHasRoughnessTexture");
        aoTextureLocation = GetUniformLocation(program, "uAoTexture");
        hasAoTextureLocation = GetUniformLocation(program, "uHasAoTexture");
        emissiveTextureLocation = GetUniformLocation(program, "uEmissiveTexture");
        hasEmissiveTextureLocation = GetUniformLocation(program, "uHasEmissiveTexture");
        packedTextureLocation = GetUniformLocation(program, "uPackedTexture");
        hasPackedTextureLocation = GetUniformLocation(program, "uHasPackedTexture");
        packedLayoutRmaLocation = GetUniformLocation(program, "uPackedLayoutRma");
        environmentIrradianceLocation = GetUniformLocation(program, "uEnvironmentIrradiance");
        environmentPrefilterLocation = GetUniformLocation(program, "uEnvironmentPrefilter");
        environmentBrdfLocation = GetUniformLocation(program, "uEnvironmentBrdfLut");
        hasEnvironmentLocation = GetUniformLocation(program, "uHasEnvironment");
        return true;
    }

    bool createFontAtlas()
    {
        glyphAtlas.clear();
        return true;
    }

    void uploadFontPages()
    {
        const auto generation = glyphAtlas.getStats().generation;
        if (generation != fontGeneration)
        {
            if (!fontTextures.empty())
                glDeleteTextures(static_cast<GLsizei>(fontTextures.size()), fontTextures.data());
            fontTextures.clear();
            fontPageRevisions.clear();
            fontGeneration = generation;
        }
        const auto& pages = glyphAtlas.getPages();
        while (fontTextures.size() < pages.size())
        {
            GLuint texture = 0;
            glGenTextures(1, &texture);
            fontTextures.push_back(texture);
            fontPageRevisions.push_back(0);
        }
        ActiveTexture(GL_TEXTURE0);
        for (std::size_t index = 0; index < pages.size(); ++index)
        {
            if (fontPageRevisions[index] == pages[index].revision)
                continue;
            const auto& page = pages[index];
            glBindTexture(GL_TEXTURE_2D, fontTextures[index]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, page.width, page.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         page.pixels.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            fontPageRevisions[index] = page.revision;
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    std::shared_ptr<const MaterialRenderProxy> errorMaterial;
    bool bindCompiledMaterial(const RenderItem& item, MaterialPass pass, MaterialGeometry geometry)
    {
        materialPrograms->setFrameBindings(shadowDepths, lightDataTexture, clusterDataTexture, activeShadowCascade,
                                           {static_cast<float>(sceneWidth), static_cast<float>(sceneHeight)});
        if (!materialPrograms->bind(*item.materialProxy, view, pass, geometry))
        {
            const auto& diagnostics = materialPrograms->GetDiagnostics();
            if (!diagnostics.empty())
                lastShaderError = diagnostics.back().message;
            if (item.materialProxy == errorMaterial)
                return false;
            if (!errorMaterial)
            {
                const auto definition = makeBuiltinPbrDefinition();
                auto unlit = definition;
                unlit.renderState.shadingModel = MaterialShadingModel::Unlit;
                auto proxy = std::make_shared<MaterialRenderProxy>();
                proxy->compiled = MaterialCompiler{}.compile(unlit).material;
                proxy->state = unlit.renderState;
                proxy->state.twoSided = true;
                for (const auto& slot : proxy->compiled->layout.numericSlots)
                {
                    const auto p = std::find_if(definition.parameters.begin(), definition.parameters.end(),
                                                [&](const auto& p) { return p.name == slot.name; });
                    proxy->numericSlots.push_back(slot.name == "BaseColor" ? Vec4{1, 0, 1, 1}
                                                                           : materialNumericSlot(p->defaultValue));
                }
                errorMaterial = proxy;
            }
            auto fallback = item;
            fallback.materialProxy = errorMaterial;
            return bindCompiledMaterial(fallback, pass, geometry);
        }
        materialPrograms->bindObject(item, view, geometry);
        if (item.materialProxy->state.twoSided)
            glDisable(GL_CULL_FACE);
        else
        {
            glEnable(GL_CULL_FACE);
            glCullFace(pass == MaterialPass::Shadow ? GL_FRONT : GL_BACK);
        }
        if (pass == MaterialPass::Base && item.materialProxy->state.blendMode == MaterialBlendMode::Alpha)
        {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
        }
        else
        {
            glDisable(GL_BLEND);
            glDepthMask(GL_TRUE);
        }
        return true;
    }
    struct LegacyReflection
    {
        std::vector<ShaderParameterInfo> parameters;
        std::unordered_map<std::string, GLint> locations;
    };
    std::unordered_map<std::string, LegacyReflection> legacyReflection;
    Vec4 effectiveNumeric(const RenderItem& item, const char* name, const Vec4 fallback) const
    {
        if (item.materialProxy && item.materialProxy->compiled)
            for (const auto& slot : item.materialProxy->compiled->layout.numericSlots)
                if (slot.name == name && slot.slot < item.materialProxy->numericSlots.size())
                    return item.materialProxy->numericSlots[slot.slot];
        return fallback;
    }
    GLuint legacyTexture(const RenderItem& item, const std::shared_ptr<TextureResource>& fallback, const int unit,
                         const bool srgb)
    {
        static const char* kNames[] = {"BaseMap",      nullptr, "NormalMap",   "MetallicMap",
                                       "RoughnessMap", "AOMap", "EmissiveMap", "PackedMap"};
        if (item.materialProxy && unit >= 0 && unit < 8 && kNames[unit])
            for (const auto& texture : item.materialProxy->textures)
                if (texture.parameterName == kNames[unit])
                    return getOrCreateTexture(texture.resource, texture.sampling == TextureSampling::SRgb,
                                              texture.version);
        return getOrCreateTexture(fallback, srgb);
    }
    void uploadMaterialParameters(const std::shared_ptr<MaterialResource>& material,
                                  const MaterialRenderProxy* proxy = nullptr)
    {
        const std::string shader = proxy ? proxy->legacyShaderPath : material ? material->GetShaderPath() : "";
        if (shader.empty())
            return;
        auto found = legacyReflection.find(shader);
        if (found == legacyReflection.end())
        {
            LegacyReflection reflection;
            reflection.parameters = ShaderPipeline::ReflectParameters(fromUtf8Path(shader));
            for (const auto& p : reflection.parameters)
                reflection.locations.emplace(p.name, GetUniformLocation(program, p.name.c_str()));
            found = legacyReflection.emplace(shader, std::move(reflection)).first;
        }
        for (const auto& parameter : found->second.parameters)
        {
            const Vec4* value = nullptr;
            if (proxy)
            {
                const auto parameterValue = proxy->legacyParameters.find(parameter.name);
                if (parameterValue != proxy->legacyParameters.end())
                    value = &parameterValue->second;
            }
            else if (material)
            {
                const auto parameterValue = material->GetParameters().find(parameter.name);
                if (parameterValue != material->GetParameters().end())
                    value = &parameterValue->second;
            }
            if (!value || parameter.type == ShaderParameterType::Texture)
                continue;
            const GLint location = found->second.locations.at(parameter.name);
            if (parameter.type == ShaderParameterType::Float)
                Uniform1f(location, value->x);
            else if (parameter.type == ShaderParameterType::Vec2)
                Uniform2f(location, value->x, value->y);
            else if (parameter.type == ShaderParameterType::Vec3)
                Uniform3f(location, value->x, value->y, value->z);
            else if (parameter.type == ShaderParameterType::Vec4)
                Uniform4f(location, value->x, value->y, value->z, value->w);
        }
    }

    GLuint createDeferredProgram(const MaterialTemplateSources& sources)
    {
        const auto fragment = sources.files.find("DeferredLighting.frag");
        const auto lighting = sources.files.find("Lighting.glsl");
        if (fragment == sources.files.end() || lighting == sources.files.end())
            return 0;
        auto text = fragment->second;
        const std::string include = "#include \"Lighting.glsl\"";
        const auto position = text.find(include);
        if (position == std::string::npos)
            return 0;
        text.replace(position, include.size(), lighting->second);
        return createLinkedProgram(kToneVertexShaderSource, text.c_str());
    }

    bool createAuxiliaryPrograms()
    {
        deferredProgram = createDeferredProgram(ShaderPipeline::loadMaterialTemplates());
        shadowProgram = createLinkedProgram(kShadowVertexShaderSource, kShadowFragmentShaderSource);
        skyProgram = createLinkedProgram(kToneVertexShaderSource, kSkyFragmentShaderSource);
        toneProgram = createLinkedProgram(kToneVertexShaderSource, kFinalToneFragmentShaderSource);
        presentProgram = createLinkedProgram(kToneVertexShaderSource, kPresentFragmentShaderSource);
        retroProgram = createLinkedProgram(kToneVertexShaderSource, kRetroFragmentShaderSource);
        hzbProgram = createLinkedProgram(kToneVertexShaderSource, kHzbFragmentShaderSource);
        gtaoProgram = createLinkedProgram(kToneVertexShaderSource, kGtaoFragmentShaderSource);
        gtaoFilterProgram = createLinkedProgram(kToneVertexShaderSource, kGtaoFilterFragmentShaderSource);
        bloomProgram = createLinkedProgram(kToneVertexShaderSource, kBloomFragmentShaderSource);
        taaProgram = createLinkedProgram(kToneVertexShaderSource, kTaaFragmentShaderSource);
        if (computeCullingSupported)
        {
            gpuCullProgram = createComputeProgram(kGpuCullComputeShaderSource);
            computeCullingSupported = gpuCullProgram != 0;
        }
        uiProgram = createLinkedProgram(kUiVertexShaderSource, kUiFragmentShaderSource);
        particleProgram = createLinkedProgram(kParticleVertexShaderSource, kParticleFragmentShaderSource);
        gpuParticleProgram = createLinkedProgram(kGpuParticleVertexShaderSource, kGpuParticleFragmentShaderSource);
        if (!shadowProgram || !skyProgram || !toneProgram || !presentProgram || !hzbProgram || !gtaoProgram ||
            !gtaoFilterProgram || !bloomProgram || !taaProgram || !uiProgram || !particleProgram || !gpuParticleProgram)
            return false;
        shadowMvpLocation = GetUniformLocation(shadowProgram, "uLightMvp");
        shadowLightViewProjectionLocation = GetUniformLocation(shadowProgram, "uLightViewProjection");
        shadowInstancedLocation = GetUniformLocation(shadowProgram, "uInstanced");
        shadowAlphaTextureLocation = GetUniformLocation(shadowProgram, "uShadowAlphaTexture");
        shadowHasAlphaTextureLocation = GetUniformLocation(shadowProgram, "uShadowHasAlphaTexture");
        shadowOpacityLocation = GetUniformLocation(shadowProgram, "uShadowOpacity");
        skyProjectionLocation = GetUniformLocation(skyProgram, "uProjection");
        skyViewLocation = GetUniformLocation(skyProgram, "uView");
        skyEnvironmentLocation = GetUniformLocation(skyProgram, "uEnvironmentSky");
        toneResolvedLocation = GetUniformLocation(toneProgram, "uResolved");
        presentSceneColorLocation = GetUniformLocation(presentProgram, "uSceneColor");
        // 像素化程序缺失只禁用该通道，不让整个设备初始化失败。
        if (retroProgram)
        {
            retroSourceLocation = GetUniformLocation(retroProgram, "uSceneColor");
            retroResolutionLocation = GetUniformLocation(retroProgram, "uResolution");
            retroBlockLocation = GetUniformLocation(retroProgram, "uBlockSize");
            retroLevelsLocation = GetUniformLocation(retroProgram, "uColorLevels");
        }
        else
            retroEnabled = false;
        exposureLocation = GetUniformLocation(toneProgram, "uExposure");
        inverseResolutionLocation = GetUniformLocation(toneProgram, "uInverseResolution");
        fxaaEnabledLocation = GetUniformLocation(toneProgram, "uFxaaEnabled");
        hzbSourceLocation = GetUniformLocation(hzbProgram, "uSource");
        hzbSourceTexelLocation = GetUniformLocation(hzbProgram, "uSourceTexel");
        gtaoDepthLocation = GetUniformLocation(gtaoProgram, "uDepth");
        gtaoInverseResolutionLocation = GetUniformLocation(gtaoProgram, "uInverseResolution");
        gtaoInverseProjectionLocation = GetUniformLocation(gtaoProgram, "uInverseProjection");
        gtaoFilterSourceLocation = GetUniformLocation(gtaoFilterProgram, "uSource");
        gtaoFilterDepthLocation = GetUniformLocation(gtaoFilterProgram, "uDepth");
        gtaoFilterInverseProjectionLocation = GetUniformLocation(gtaoFilterProgram, "uInverseProjection");
        bloomSourceLocation = GetUniformLocation(bloomProgram, "uSource");
        bloomSourceTexelLocation = GetUniformLocation(bloomProgram, "uSourceTexel");
        bloomExtractLocation = GetUniformLocation(bloomProgram, "uExtract");
        taaSceneLocation = GetUniformLocation(taaProgram, "uScene");
        taaAmbientLocation = GetUniformLocation(taaProgram, "uAmbient");
        taaVelocityLocation = GetUniformLocation(taaProgram, "uVelocity");
        taaHistoryLocation = GetUniformLocation(taaProgram, "uHistory");
        taaDepthLocation = GetUniformLocation(taaProgram, "uDepth");
        taaHistoryDepthLocation = GetUniformLocation(taaProgram, "uHistoryDepth");
        taaReprojectDepthLocation = GetUniformLocation(taaProgram, "uReprojectDepth");
        taaDepthRangeLocation = GetUniformLocation(taaProgram, "uDepthRange");
        taaGtaoLocation = GetUniformLocation(taaProgram, "uGtao");
        taaInverseResolutionLocation = GetUniformLocation(taaProgram, "uInverseResolution");
        taaJitterDeltaLocation = GetUniformLocation(taaProgram, "uJitterDelta");
        taaHistoryValidLocation = GetUniformLocation(taaProgram, "uHistoryValid");
        taaEnabledLocation = GetUniformLocation(taaProgram, "uTaaEnabled");
        for (std::size_t index = 0; index < taaBloomLocations.size(); ++index)
            taaBloomLocations[index] = GetUniformLocation(taaProgram, ("uBloom" + std::to_string(index)).c_str());
        if (gpuCullProgram)
        {
            gpuCullPreviousViewProjectionLocation = GetUniformLocation(gpuCullProgram, "uPreviousViewProjection");
            gpuCullInputCountLocation = GetUniformLocation(gpuCullProgram, "uInputCount");
            gpuCullHzbValidLocation = GetUniformLocation(gpuCullProgram, "uHzbValid");
            gpuCullHzbCountLocation = GetUniformLocation(gpuCullProgram, "uHzbCount");
            for (std::size_t index = 0; index < gpuCullHzbLocations.size(); ++index)
                gpuCullHzbLocations[index] =
                    GetUniformLocation(gpuCullProgram, ("uHzb[" + std::to_string(index) + "]").c_str());
        }
        GenVertexArrays(1, &fullScreenVao);
        BindVertexArray(fullScreenVao);
        GenBuffers(1, &particleInstanceBuffer);
        BindBuffer(GL_ARRAY_BUFFER, particleInstanceBuffer);
        constexpr GLsizei kParticleStride = sizeof(float) * 12;
        for (GLuint attribute = 0; attribute < 3; ++attribute)
        {
            VertexAttribPointer(attribute, 4, GL_FLOAT, GL_FALSE, kParticleStride,
                                reinterpret_cast<void*>(static_cast<std::uintptr_t>(attribute * sizeof(float) * 4)));
            EnableVertexAttribArray(attribute);
            VertexAttribDivisor(attribute, 1);
        }
        BindVertexArray(0);
        GenBuffers(1, &lightDataBuffer);
        glGenTextures(1, &lightDataTexture);
        GenBuffers(1, &clusterDataBuffer);
        glGenTextures(1, &clusterDataTexture);
        uiViewportLocation = GetUniformLocation(uiProgram, "uViewport");
        uiColorLocation = GetUniformLocation(uiProgram, "uColor");
        uiTextureLocation = GetUniformLocation(uiProgram, "uUiTexture");
        uiHasTextureLocation = GetUniformLocation(uiProgram, "uHasUiTexture");
        particleViewLocation = GetUniformLocation(particleProgram, "uParticleView");
        particleProjectionLocation = GetUniformLocation(particleProgram, "uParticleProjection");
        particleJitterVelocityLocation = GetUniformLocation(particleProgram, "uParticleJitterVelocity");
        particlePositionLocation = GetUniformLocation(particleProgram, "uParticlePosition");
        particleSizeLocation = GetUniformLocation(particleProgram, "uParticleSize");
        particleColorLocation = GetUniformLocation(particleProgram, "uParticleColor");
        particleTextureLocation = GetUniformLocation(particleProgram, "uParticleTexture");
        particleHasTextureLocation = GetUniformLocation(particleProgram, "uHasParticleTexture");
        gpuParticleViewLocation = GetUniformLocation(gpuParticleProgram, "uParticleView");
        gpuParticleProjectionLocation = GetUniformLocation(gpuParticleProgram, "uParticleProjection");
        gpuParticleJitterVelocityLocation = GetUniformLocation(gpuParticleProgram, "uParticleJitterVelocity");
        gpuEmitterPositionLocation = GetUniformLocation(gpuParticleProgram, "uEmitterPosition");
        gpuEmitterGravityLocation = GetUniformLocation(gpuParticleProgram, "uEmitterGravity");
        gpuEmitterStartColorLocation = GetUniformLocation(gpuParticleProgram, "uEmitterStartColor");
        gpuEmitterEndColorLocation = GetUniformLocation(gpuParticleProgram, "uEmitterEndColor");
        gpuEmitterParamsLocation = GetUniformLocation(gpuParticleProgram, "uEmitterParams");
        gpuEmitterFlipbookLocation = GetUniformLocation(gpuParticleProgram, "uEmitterFlipbook");
        gpuEmitterTimeLocation = GetUniformLocation(gpuParticleProgram, "uEmitterTime");
        gpuEmitterCapacityLocation = GetUniformLocation(gpuParticleProgram, "uEmitterCapacity");
        gpuEmitterFpsLocation = GetUniformLocation(gpuParticleProgram, "uEmitterFps");
        gpuParticleTextureLocation = GetUniformLocation(gpuParticleProgram, "uParticleTexture");
        gpuParticleHasTextureLocation = GetUniformLocation(gpuParticleProgram, "uHasParticleTexture");
        GenVertexArrays(1, &uiVao);
        BindVertexArray(uiVao);
        GenBuffers(1, &uiVertexBuffer);
        BindBuffer(GL_ARRAY_BUFFER, uiVertexBuffer);
        GenBuffers(1, &uiIndexBuffer);
        BindBuffer(GL_ELEMENT_ARRAY_BUFFER, uiIndexBuffer);
        VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(UiVertex),
                            reinterpret_cast<void*>(offsetof(UiVertex, position)));
        EnableVertexAttribArray(0);
        VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(UiVertex),
                            reinterpret_cast<void*>(offsetof(UiVertex, uv)));
        EnableVertexAttribArray(1);
        BindVertexArray(0);
        return fullScreenVao != 0 && uiVao != 0 && createFontAtlas();
    }

    void watchShaderSources(const MaterialTemplateSources& templates, const ShaderPreprocessResult& vertex,
                            const ShaderPreprocessResult& fragment)
    {
        shaderDependencyWatchers.clear();
        shaderDependencyPresence.clear();
        const auto watch = [&](const std::filesystem::path& path)
        {
            const auto key = path.generic_string();
            std::error_code error;
            shaderDependencyPresence[key] = std::filesystem::exists(path, error);
            shaderDependencyWatchers[key].hasChanged(path);
        };
        for (const auto& dependency : vertex.dependencies)
            watch(dependency);
        for (const auto& dependency : fragment.dependencies)
            watch(dependency);
        for (const auto& source : templates.files)
            watch(std::filesystem::path("assets/shaders/material") / source.first);
    }
    bool reloadRenderShaders()
    {
        const auto templates = ShaderPipeline::loadMaterialTemplates();
        const auto vertex = ShaderPipeline::preprocess(vertexShaderPath),
                   fragment = ShaderPipeline::preprocess(fragmentShaderPath);
        const bool embedded = PlatformFile::readAllText(vertexShaderPath).empty() &&
                              PlatformFile::readAllText(fragmentShaderPath).empty();
        if ((!vertex.success || !fragment.success) && !embedded)
        {
            lastShaderError = !vertex.success ? vertex.error : fragment.error;
            return false;
        }
        if (!materialPrograms->validateTemplates(templates))
        {
            const auto& diagnostics = materialPrograms->GetDiagnostics();
            if (!diagnostics.empty())
                lastShaderError = diagnostics.back().message;
            return false;
        }
        const GLuint candidate = createDeferredProgram(templates);
        if (!candidate)
            return false;
        const GLuint defaultCandidate = createLinkedProgram(embedded ? kVertexShaderSource : vertex.source.c_str(),
                                                            embedded ? kFragmentShaderSource : fragment.source.c_str());
        if (!defaultCandidate)
        {
            DeleteProgram(candidate);
            return false;
        }
        // No live program is replaced until every candidate has compiled and linked.
        createDefaultProgram(nullptr, nullptr, defaultCandidate);
        if (deferredProgram)
            DeleteProgram(deferredProgram);
        deferredProgram = candidate;
        materialPrograms->setTemplates(templates);
        legacyReflection.clear();
        historyValid = false;
        watchShaderSources(templates, vertex, fragment);
        return true;
    }
    void checkShaderHotReload()
    {
        bool changed = vertexShaderWatcher.hasChanged(vertexShaderPath);
        changed = fragmentShaderWatcher.hasChanged(fragmentShaderPath) || changed;
        for (auto& watcher : shaderDependencyWatchers)
        {
            std::error_code error;
            const bool present = std::filesystem::exists(watcher.first, error);
            changed = present != shaderDependencyPresence[watcher.first] || changed;
            shaderDependencyPresence[watcher.first] = present;
            changed = watcher.second.hasChanged(watcher.first) || changed;
        }
        if (changed && !reloadRenderShaders())
            SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Shader reload failed; keeping previous programs: %s",
                        lastShaderError.c_str());
    }

    const GpuMesh* getOrCreateMesh(const std::shared_ptr<MeshResource>& resource)
    {
        if (!resource || !resource->isReady())
            return nullptr;
        const GpuCacheKey key{resource->getContentVersion()};
        if (auto found = meshes.find(key); found != meshes.end())
        {
            found->second.lastUse = ++cacheAccess;
            return &found->second;
        }
        GpuMesh mesh;
        mesh.owner = resource;
        mesh.lastUse = ++cacheAccess;
        GenVertexArrays(1, &mesh.vao);
        BindVertexArray(mesh.vao);
        GenBuffers(1, &mesh.vertexBuffer);
        BindBuffer(GL_ARRAY_BUFFER, mesh.vertexBuffer);
        const auto& vertices = resource->GetVertices();
        const auto& indices = resource->GetIndices();
        const std::size_t requiredBytes = vertices.size() * sizeof(MeshVertex) + indices.size() * sizeof(std::uint32_t);
        BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices.size() * sizeof(MeshVertex)), vertices.data(),
                   GL_STATIC_DRAW);
        GenBuffers(1, &mesh.indexBuffer);
        BindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh.indexBuffer);
        BufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indices.size() * sizeof(std::uint32_t)),
                   indices.data(), GL_STATIC_DRAW);
        VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, position)));
        EnableVertexAttribArray(0);
        VertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, normal)));
        EnableVertexAttribArray(1);
        BindVertexArray(0);
        BindVertexArray(mesh.vao);
        VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, uv)));
        EnableVertexAttribArray(2);
        VertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, tangent)));
        EnableVertexAttribArray(3);
        VertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, boneIndices)));
        EnableVertexAttribArray(4);
        VertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(MeshVertex),
                            reinterpret_cast<void*>(offsetof(MeshVertex, boneWeights)));
        EnableVertexAttribArray(5);
        // 已启用的顶点属性即使在 Shader 分支中未使用也可能被驱动抓取；普通绘制必须有合法的实例属性 0。
        const Mat4 identityInstance = Mat4::identity();
        GenBuffers(1, &mesh.instanceBuffer);
        BindBuffer(GL_ARRAY_BUFFER, mesh.instanceBuffer);
        BufferData(GL_ARRAY_BUFFER, sizeof(Mat4), identityInstance.Data(), GL_DYNAMIC_DRAW);
        for (GLuint column = 0; column < 4; ++column)
        {
            VertexAttribPointer(8 + column, 4, GL_FLOAT, GL_FALSE, sizeof(Mat4),
                                reinterpret_cast<void*>(static_cast<std::uintptr_t>(column * sizeof(float) * 4)));
            EnableVertexAttribArray(8 + column);
            VertexAttribDivisor(8 + column, 1);
        }
        GenBuffers(1, &mesh.previousInstanceBuffer);
        BindBuffer(GL_ARRAY_BUFFER, mesh.previousInstanceBuffer);
        BufferData(GL_ARRAY_BUFFER, sizeof(Mat4), identityInstance.Data(), GL_DYNAMIC_DRAW);
        for (GLuint column = 0; column < 4; ++column)
        {
            VertexAttribPointer(12 + column, 4, GL_FLOAT, GL_FALSE, sizeof(Mat4),
                                reinterpret_cast<void*>(static_cast<std::uintptr_t>(column * sizeof(float) * 4)));
            EnableVertexAttribArray(12 + column);
            VertexAttribDivisor(12 + column, 1);
        }
        GenBuffers(1, &mesh.indirectBuffer);
        BindBuffer(0x8F3F, mesh.indirectBuffer);
        BufferData(0x8F3F, sizeof(std::uint32_t) * 5, nullptr, GL_DYNAMIC_DRAW);
        BindBuffer(0x8F3F, 0);
        GenBuffers(1, &mesh.cullInputBuffer);
        BindBuffer(0x90D2, mesh.cullInputBuffer);
        BufferData(0x90D2, 0, nullptr, GL_DYNAMIC_DRAW);
        BindBuffer(0x90D2, 0);
        BindVertexArray(0);
        mesh.indexCount = static_cast<GLsizei>(indices.size());
        mesh.byteSize = requiredBytes;
        return &meshes.emplace(key, mesh).first->second;
    }

    GLuint getOrCreateTexture(const std::shared_ptr<TextureResource>& resource, const bool srgb,
                              const std::uint64_t version = 0)
    {
        if (!resource || !resource->isReady())
            return 0;
        const GpuCacheKey key{resource->getContentVersion(), version, srgb};
        if (auto found = textures.find(key); found != textures.end())
        {
            found->second.lastUse = ++cacheAccess;
            return found->second.id;
        }
        const std::size_t requiredBytes = resource->getByteSize();
        GLuint texture = 0;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        if (maximumAnisotropy > 1.0f)
            glTexParameterf(GL_TEXTURE_2D, 0x84FE, maximumAnisotropy);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (resource->getCompression() != TextureResource::Compression::None)
        {
            GLenum format = 0;
            switch (resource->getCompression())
            {
            case TextureResource::Compression::BC1:
                format = srgb ? 0x8C4D : 0x83F1;
                break;
            case TextureResource::Compression::BC2:
                format = srgb ? 0x8C4E : 0x83F2;
                break;
            case TextureResource::Compression::BC3:
                format = srgb ? 0x8C4F : 0x83F3;
                break;
            case TextureResource::Compression::BC4:
                format = 0x8DBB;
                break;
            case TextureResource::Compression::BC5:
                format = 0x8DBD;
                break;
            case TextureResource::Compression::BC6H:
                format = 0x8E8F;
                break;
            case TextureResource::Compression::BC7:
                format = srgb ? 0x8E8D : 0x8E8C;
                break;
            default:
                break;
            }
            const auto& blocks = resource->GetData();
            for (std::size_t mip = 0; mip < resource->GetMipLevels().size(); ++mip)
            {
                const auto& level = resource->GetMipLevels()[mip];
                CompressedTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), format, level.width, level.height, 0,
                                     static_cast<GLsizei>(level.size), blocks.data() + level.offset);
            }
        }
        else if (resource->isHdr())
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, resource->getWidth(), resource->getHeight(), 0, GL_RGBA,
                         GL_FLOAT, resource->GetFloatData().data());
        else
            glTexImage2D(GL_TEXTURE_2D, 0, srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, resource->getWidth(),
                         resource->getHeight(), 0, GL_RGBA, GL_UNSIGNED_BYTE, resource->GetData().data());
        if (resource->getCompression() == TextureResource::Compression::None || resource->GetMipLevels().size() <= 1)
            GenerateMipmap(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, 0);
        textures.emplace(key, GpuTexture{texture, requiredBytes, resource, ++cacheAccess});
        return texture;
    }

    GLuint getOrCreateUiTexture(const std::string& path)
    {
        if (path.empty())
            return 0;
        auto found = uiTextureResources.find(path);
        if (found == uiTextureResources.end())
        {
            auto resource = std::make_shared<TextureResource>();
            if (!resource->load(path))
                return 0;
            found = uiTextureResources.emplace(path, std::move(resource)).first;
        }
        return getOrCreateTexture(found->second, true);
    }

    void drawUiGeometry(const std::vector<UiVertex>& vertices, const std::vector<std::uint32_t>& indices,
                        const Vec4& color, const GLuint texture, const int width, const int height)
    {
        if (vertices.empty() || indices.empty())
            return;
        UseProgram(uiProgram);
        Uniform2f(uiViewportLocation, static_cast<float>(width), static_cast<float>(height));
        Uniform4f(uiColorLocation, color.x, color.y, color.z, color.w);
        Uniform1i(uiTextureLocation, 0);
        Uniform1i(uiHasTextureLocation, texture ? 1 : 0);
        ActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        BindVertexArray(uiVao);
        BindBuffer(GL_ARRAY_BUFFER, uiVertexBuffer);
        BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices.size() * sizeof(UiVertex)), vertices.data(),
                   GL_DYNAMIC_DRAW);
        BindBuffer(GL_ELEMENT_ARRAY_BUFFER, uiIndexBuffer);
        BufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indices.size() * sizeof(std::uint32_t)),
                   indices.data(), GL_DYNAMIC_DRAW);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indices.size()), GL_UNSIGNED_INT, nullptr);
        ++submittedDraws;
        BindVertexArray(0);
    }
};

SdlGlRenderDevice::SdlGlRenderDevice(const int width, const int height, std::string title)
    : m_impl(std::make_unique<Impl>()), m_width(width), m_height(height), m_title(std::move(title))
{
}
SdlGlRenderDevice::~SdlGlRenderDevice()
{
    shutdown();
}

// 先创建窗口和上下文，再探测扩展能力；可选功能失败时降级，核心着色器失败则终止初始化。
bool SdlGlRenderDevice::initialize()
{
    m_impl->platform.beforeCreateWindow = []
    {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    };
    if (!m_impl->platform.initialize(m_width, m_height, m_title,
                                     SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN |
                                         SDL_WINDOW_ALLOW_HIGHDPI))
        return false;
    m_impl->window = m_impl->platform.get();
    m_impl->context = SDL_GL_CreateContext(m_impl->window);
    if (!m_impl->context || !m_impl->loadFunctions())
    {
        shutdown();
        return false;
    }
    // Core Profile 不允许 glGetString(GL_EXTENSIONS)，由 SDL 使用 glGetStringi 查询。
    if (SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic"))
        glGetFloatv(0x84FF, &m_impl->maximumAnisotropy);
    const auto vertexSource = ShaderPipeline::preprocess(m_impl->vertexShaderPath),
               fragmentSource = ShaderPipeline::preprocess(m_impl->fragmentShaderPath);
    if (!vertexSource.success || !fragmentSource.success)
        SDL_Log("Default shader files unavailable; using embedded default render shaders.");
    const bool programCreated =
        vertexSource.success && fragmentSource.success
            ? m_impl->createDefaultProgram(vertexSource.source.c_str(), fragmentSource.source.c_str())
            : m_impl->createDefaultProgram();
    if (!programCreated || !m_impl->createAuxiliaryPrograms() || !m_impl->createShadowTarget())
    {
        shutdown();
        return false;
    }
    m_impl->materialPrograms =
        std::make_unique<GlMaterialProgramCache>([this](const auto& texture, bool srgb, std::uint64_t version)
                                                 { return m_impl->getOrCreateTexture(texture, srgb, version); });
    if (!m_impl->materialPrograms->initialize())
    {
        shutdown();
        return false;
    }
    m_impl->GenQueries(2, m_impl->timerQueries);
    m_impl->watchShaderSources(ShaderPipeline::loadMaterialTemplates(), vertexSource, fragmentSource);
    m_impl->vertexShaderWatcher.hasChanged(m_impl->vertexShaderPath);
    m_impl->fragmentShaderWatcher.hasChanged(m_impl->fragmentShaderPath);
    SDL_GL_SetSwapInterval(1);
    SDL_StopTextInput();
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    int drawableWidth = 0, drawableHeight = 0;
    SDL_GL_GetDrawableSize(m_impl->window, &drawableWidth, &drawableHeight);
    if (drawableHeight > 0)
        m_aspect = static_cast<float>(drawableWidth) / static_cast<float>(drawableHeight);
    m_impl->sceneTargetEnabled = true;
    m_impl->presentSceneToWindow = true;
    if (!m_impl->createSceneTarget(std::max(1, drawableWidth), std::max(1, drawableHeight)))
    {
        shutdown();
        return false;
    }
    return true;
}

// GPU 缓存必须先于 OpenGL Context 清空，否则驱动无法安全释放对应对象。
void SdlGlRenderDevice::shutdown()
{
    if (!m_impl)
        return;
    if (m_impl->context)
    {
        m_impl->materialPrograms.reset();
        m_impl->destroySceneTarget();
        m_impl->destroyShadowTarget();
        if (m_impl->timerQueries[0])
        {
            m_impl->DeleteQueries(2, m_impl->timerQueries);
            m_impl->timerQueries[0] = m_impl->timerQueries[1] = 0;
        }
        m_impl->trimCaches(true);
        if (!m_impl->fontTextures.empty())
            glDeleteTextures(static_cast<GLsizei>(m_impl->fontTextures.size()), m_impl->fontTextures.data());
        m_impl->fontTextures.clear();
        m_impl->fontPageRevisions.clear();
        m_impl->glyphAtlas.clear();
        m_impl->fontGeneration = 0;
        if (m_impl->program)
        {
            m_impl->DeleteProgram(m_impl->program);
            m_impl->program = 0;
        }
        if (m_impl->shadowProgram)
        {
            m_impl->DeleteProgram(m_impl->shadowProgram);
            m_impl->shadowProgram = 0;
        }
        if (m_impl->skyProgram)
        {
            m_impl->DeleteProgram(m_impl->skyProgram);
            m_impl->skyProgram = 0;
        }
        if (m_impl->toneProgram)
        {
            m_impl->DeleteProgram(m_impl->toneProgram);
            m_impl->toneProgram = 0;
        }
        if (m_impl->presentProgram)
        {
            m_impl->DeleteProgram(m_impl->presentProgram);
            m_impl->presentProgram = 0;
        }
        for (GLuint* program : {&m_impl->deferredProgram, &m_impl->hzbProgram, &m_impl->gtaoProgram,
                                &m_impl->gtaoFilterProgram, &m_impl->bloomProgram, &m_impl->taaProgram})
        {
            if (*program)
            {
                m_impl->DeleteProgram(*program);
                *program = 0;
            }
        }
        if (m_impl->gpuCullProgram)
        {
            m_impl->DeleteProgram(m_impl->gpuCullProgram);
            m_impl->gpuCullProgram = 0;
        }
        if (m_impl->uiProgram)
        {
            m_impl->DeleteProgram(m_impl->uiProgram);
            m_impl->uiProgram = 0;
        }
        if (m_impl->particleProgram)
        {
            m_impl->DeleteProgram(m_impl->particleProgram);
            m_impl->particleProgram = 0;
        }
        if (m_impl->gpuParticleProgram)
        {
            m_impl->DeleteProgram(m_impl->gpuParticleProgram);
            m_impl->gpuParticleProgram = 0;
        }
        if (m_impl->fullScreenVao)
        {
            m_impl->DeleteVertexArrays(1, &m_impl->fullScreenVao);
            m_impl->fullScreenVao = 0;
        }
        if (m_impl->particleInstanceBuffer)
        {
            m_impl->DeleteBuffers(1, &m_impl->particleInstanceBuffer);
            m_impl->particleInstanceBuffer = 0;
        }
        for (GLuint* buffer : {&m_impl->lightDataBuffer, &m_impl->clusterDataBuffer})
        {
            if (*buffer)
            {
                m_impl->DeleteBuffers(1, buffer);
                *buffer = 0;
            }
        }
        for (GLuint* texture : {&m_impl->lightDataTexture, &m_impl->clusterDataTexture})
        {
            if (*texture)
            {
                glDeleteTextures(1, texture);
                *texture = 0;
            }
        }
        if (m_impl->uiVertexBuffer)
        {
            m_impl->DeleteBuffers(1, &m_impl->uiVertexBuffer);
            m_impl->uiVertexBuffer = 0;
        }
        if (m_impl->uiIndexBuffer)
        {
            m_impl->DeleteBuffers(1, &m_impl->uiIndexBuffer);
            m_impl->uiIndexBuffer = 0;
        }
        if (m_impl->uiVao)
        {
            m_impl->DeleteVertexArrays(1, &m_impl->uiVao);
            m_impl->uiVao = 0;
        }
        SDL_GL_DeleteContext(m_impl->context);
        m_impl->context = nullptr;
    }
    m_impl->platform.shutdown();
    m_impl->window = nullptr;
}

bool SdlGlRenderDevice::pumpEvents()
{
    m_impl->checkShaderHotReload();
    const bool running = m_impl->platform.pumpEvents(getViewportSize());
    if (m_impl->window)
    {
        int width = 0, height = 0;
        SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
        if (height > 0)
            m_aspect = static_cast<float>(width) / static_cast<float>(height);
        glViewport(0, 0, width, height);
    }
    return running;
}

const InputState& SdlGlRenderDevice::GetInputState() const
{
    return m_impl->platform.input;
}
float SdlGlRenderDevice::getAspectRatio() const
{
    return m_impl && m_impl->sceneTargetEnabled && m_impl->sceneHeight > 0
               ? static_cast<float>(m_impl->sceneWidth) / static_cast<float>(m_impl->sceneHeight)
               : m_aspect;
}
Vec2 SdlGlRenderDevice::getViewportSize() const
{
    if (m_impl && m_impl->sceneTargetEnabled)
        return {static_cast<float>(m_impl->sceneWidth), static_cast<float>(m_impl->sceneHeight)};
    int width = 0, height = 0;
    if (m_impl && m_impl->window)
        SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
    return {static_cast<float>(width), static_cast<float>(height)};
}
void SdlGlRenderDevice::setEscapeQuits(const bool enabled)
{
    m_impl->platform.escapeQuits = enabled;
}
// 相对鼠标模式只在有窗口时生效；SDL 会把光标锁在窗口内并持续给出 xrel/yrel。
void SdlGlRenderDevice::setMouseCapture(const bool captured)
{
    m_impl->platform.setMouseCapture(captured);
}
bool SdlGlRenderDevice::isMouseCaptured() const
{
    return m_impl->platform.isMouseCaptured();
}

void SdlGlRenderDevice::setRetroPostProcess(const bool enabled, const float blockSize, const float colorLevels)
{
    if (!m_impl)
        return;
    // 参数在这里夹紧而不是信任调用方：块尺寸 0 会退化成逐像素采样，色阶 0 会全黑。
    m_impl->retroBlockSize = std::clamp(blockSize, 1.0f, 16.0f);
    m_impl->retroColorLevels = std::clamp(colorLevels, 2.0f, 256.0f);
    const bool retroEnabled = enabled && m_impl->retroProgram != 0;
    if (retroEnabled != m_impl->retroEnabled)
        m_impl->historyValid = false;
    m_impl->retroEnabled = retroEnabled;
}
bool SdlGlRenderDevice::isRetroPostProcessEnabled() const
{
    return m_impl && m_impl->retroEnabled && m_impl->retroProgram != 0;
}
float SdlGlRenderDevice::getDpiScale() const
{
    return m_impl->platform.dpiScale;
}

float SdlGlRenderDevice::getRetroBlockSize() const
{
    return m_impl ? m_impl->retroBlockSize : 3.0f;
}
float SdlGlRenderDevice::getRetroColorLevels() const
{
    return m_impl ? m_impl->retroColorLevels : 32.0f;
}

void SdlGlRenderDevice::beginShadowPass(const FrameView& view, const std::size_t cascadeIndex)
{
    m_impl->retireOffscreenFrame();
    m_impl->view = view;
    m_impl->activeShadowCascade = std::min(cascadeIndex, FrameView::kMaxShadowCascades - 1);
    // 三个阴影级联属于同一帧，GL_TIME_ELAPSED 查询不能嵌套开启。
    if (!m_impl->timerActive)
    {
        const int previous = (m_impl->timerIndex + 1) % 2;
        if (m_impl->timerIssued[previous])
        {
            GLint available = GL_FALSE;
            m_impl->GetQueryObjectiv(m_impl->timerQueries[previous], GL_QUERY_RESULT_AVAILABLE, &available);
            if (available == GL_TRUE)
            {
                GLuint64 nanoseconds = 0;
                m_impl->GetQueryObjectui64v(m_impl->timerQueries[previous], GL_QUERY_RESULT, &nanoseconds);
                m_impl->lastGpuFrameMilliseconds = static_cast<float>(nanoseconds) / 1000000.0f;
            }
        }
        m_impl->BeginQuery(GL_TIME_ELAPSED, m_impl->timerQueries[m_impl->timerIndex]);
        m_impl->timerActive = true;
    }
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->shadowFramebuffers[m_impl->activeShadowCascade]);
    glViewport(0, 0, m_impl->shadowResolution, m_impl->shadowResolution);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(2.0f, 4.0f);
    glClear(GL_DEPTH_BUFFER_BIT);
    m_impl->UseProgram(m_impl->shadowProgram);
    m_impl->Uniform1i(m_impl->shadowAlphaTextureLocation, 0);
}

void SdlGlRenderDevice::drawShadow(const RenderItem& item)
{
    if (item.materialProxy)
    {
        const auto geometry = item.skinMatrices.empty() ? MaterialGeometry::Static : MaterialGeometry::Skinned;
        if (!m_impl->bindCompiledMaterial(item, MaterialPass::Shadow, geometry))
            return;
        const auto* compiledMesh = m_impl->getOrCreateMesh(item.mesh);
        if (!compiledMesh)
            return;
        m_impl->BindVertexArray(compiledMesh->vao);
        glDrawElements(GL_TRIANGLES, compiledMesh->indexCount, GL_UNSIGNED_INT, nullptr);
        ++m_impl->submittedDraws;
        m_impl->BindVertexArray(0);
        return;
    }
    m_impl->UseProgram(m_impl->shadowProgram);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    const auto* mesh = m_impl->getOrCreateMesh(item.mesh);
    if (!mesh)
        return;
    const Mat4 lightMvp = m_impl->view.shadowViewProjections[m_impl->activeShadowCascade] * item.model;
    m_impl->UniformMatrix4fv(m_impl->shadowMvpLocation, 1, GL_FALSE, lightMvp.Data());
    m_impl->Uniform1i(m_impl->shadowInstancedLocation, 0);
    const GLuint alphaTexture = m_impl->getOrCreateTexture(item.texture, true);
    m_impl->ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, alphaTexture);
    m_impl->Uniform1i(m_impl->shadowHasAlphaTextureLocation, alphaTexture ? 1 : 0);
    const float opacity = item.material ? item.material->getBaseColor().w : 1.0f;
    m_impl->Uniform1f(m_impl->shadowOpacityLocation, opacity);
    m_impl->BindVertexArray(mesh->vao);
    glDrawElements(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr);
    ++m_impl->submittedDraws;
    m_impl->BindVertexArray(0);
}

void SdlGlRenderDevice::drawShadowInstanced(const std::vector<RenderItem>& items)
{
    if (items.empty())
        return;
    if (items.front().materialProxy)
    {
        if (!m_impl->bindCompiledMaterial(items.front(), MaterialPass::Shadow, MaterialGeometry::Instanced))
            return;
        auto* mesh = const_cast<Impl::GpuMesh*>(m_impl->getOrCreateMesh(items.front().mesh));
        if (!mesh)
            return;
        std::vector<Mat4> models;
        for (const auto& item : items)
            models.push_back(item.model);
        m_impl->BindVertexArray(mesh->vao);
        m_impl->BindBuffer(GL_ARRAY_BUFFER, mesh->instanceBuffer);
        m_impl->BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(models.size() * sizeof(Mat4)), models.data(),
                           GL_DYNAMIC_DRAW);
        m_impl->DrawElementsInstanced(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr,
                                      static_cast<GLsizei>(models.size()));
        ++m_impl->submittedDraws;
        m_impl->BindVertexArray(0);
        return;
    }
    m_impl->UseProgram(m_impl->shadowProgram);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    auto* mesh = const_cast<Impl::GpuMesh*>(m_impl->getOrCreateMesh(items.front().mesh));
    if (!mesh)
        return;
    std::vector<Mat4> models;
    models.reserve(items.size());
    for (const auto& item : items)
        models.push_back(item.model);
    m_impl->BindVertexArray(mesh->vao);
    m_impl->BindBuffer(GL_ARRAY_BUFFER, mesh->instanceBuffer);
    m_impl->BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(models.size() * sizeof(Mat4)), models.data(),
                       GL_DYNAMIC_DRAW);
    m_impl->Uniform1i(m_impl->shadowInstancedLocation, 1);
    m_impl->UniformMatrix4fv(m_impl->shadowLightViewProjectionLocation, 1, GL_FALSE,
                             m_impl->view.shadowViewProjections[m_impl->activeShadowCascade].Data());
    const GLuint alphaTexture = m_impl->getOrCreateTexture(items.front().texture, true);
    m_impl->ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, alphaTexture);
    m_impl->Uniform1i(m_impl->shadowHasAlphaTextureLocation, alphaTexture ? 1 : 0);
    m_impl->Uniform1f(m_impl->shadowOpacityLocation,
                      items.front().material ? items.front().material->getBaseColor().w : 1.0f);
    m_impl->DrawElementsInstanced(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr,
                                  static_cast<GLsizei>(models.size()));
    ++m_impl->submittedDraws;
    m_impl->BindVertexArray(0);
}

void SdlGlRenderDevice::endShadowPass()
{
    glDisable(GL_POLYGON_OFFSET_FILL);
    glCullFace(GL_BACK);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, 0);
}

// 保存本帧公共常量并准备离屏颜色、深度和运动矢量目标，后处理统一从这些目标读取。
bool SdlGlRenderDevice::supportsDeferredRendering() const
{
    return m_impl && m_impl->sceneTargetEnabled && m_impl->deferred.geometry && m_impl->deferredProgram;
}
void SdlGlRenderDevice::beginGBufferPass()
{
    if (!supportsDeferredRendering())
        return;
    m_impl->deferred.active = true;
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->deferred.geometry);
    glViewport(0, 0, m_impl->sceneWidth, m_impl->sceneHeight);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glClearColor(0, 0, 0, 0);
    // Scene setup already cleared shared depth and velocity; clear all surface attachments.
    glClear(GL_COLOR_BUFFER_BIT);
}
void SdlGlRenderDevice::endGBufferPass()
{
    m_impl->deferred.active = false;
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->sceneFramebuffer);
}
void SdlGlRenderDevice::executeDeferredLighting()
{
    if (!supportsDeferredRendering())
        return;
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->deferred.lighting);
    glViewport(0, 0, m_impl->sceneWidth, m_impl->sceneHeight);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    m_impl->materialPrograms->setFrameBindings(m_impl->shadowDepths, m_impl->lightDataTexture,
                                               m_impl->clusterDataTexture, 0,
                                               {float(m_impl->sceneWidth), float(m_impl->sceneHeight)});
    m_impl->materialPrograms->bindLightingProgram(m_impl->deferredProgram, m_impl->view);
    const auto uniform = [&](const char* name) { return m_impl->GetUniformLocation(m_impl->deferredProgram, name); };
    const char* names[] = {"uGBufferBase", "uGBufferNormal", "uGBufferEmissive", "uGBufferFlags", "uGBufferDepth"};
    for (int i = 0; i < 5; ++i)
    {
        m_impl->ActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, i < 4 ? m_impl->deferred.textures[i] : m_impl->sceneDepth);
        m_impl->Uniform1i(uniform(names[i]), i);
    }
    const auto inverse = inverseCameraViewProjection(m_impl->view);
    m_impl->UniformMatrix4fv(uniform("uInverseViewProjection"), 1, GL_FALSE, inverse.Data());
    m_impl->BindVertexArray(m_impl->fullScreenVao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    ++m_impl->submittedDraws;
    m_impl->BindVertexArray(0);
    // Unbind sampled attachments before returning to geometry output.
    for (int i = 0; i < 5; ++i)
    {
        m_impl->ActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    m_impl->ActiveTexture(GL_TEXTURE0);
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->sceneFramebuffer);
    m_impl->UseProgram(m_impl->program);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glEnable(GL_CULL_FACE);
}

void SdlGlRenderDevice::beginFrame(const FrameView& view)
{
    m_impl->retireOffscreenFrame();
    m_impl->deferred.active = false;
    if (m_impl->materialPrograms)
        m_impl->materialPrograms->retireUnused();
    if (view.resetTemporalHistory || m_impl->view.renderMode != view.renderMode)
        m_impl->historyValid = false;
    m_impl->view = view;
    if (m_impl->sceneTargetEnabled && m_impl->presentSceneToWindow)
    {
        int width = 0, height = 0;
        SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
        if (width > 0 && height > 0 && (width != m_impl->sceneWidth || height != m_impl->sceneHeight))
            m_impl->createSceneTarget(width, height);
    }
    if (m_impl->sceneTargetEnabled && m_impl->sceneFramebuffer)
    {
        m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->sceneFramebuffer);
        glViewport(0, 0, m_impl->sceneWidth, m_impl->sceneHeight);
    }
    else
    {
        m_impl->BindFramebuffer(GL_FRAMEBUFFER, 0);
        int width = 0, height = 0;
        SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
        glViewport(0, 0, width, height);
    }
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    m_impl->UseProgram(m_impl->program);
    const Mat4 viewProjection = view.projection * view.view;
    m_impl->UniformMatrix4fv(m_impl->viewProjectionLocation, 1, GL_FALSE, viewProjection.Data());
    m_impl->UniformMatrix4fv(m_impl->previousViewProjectionLocation, 1, GL_FALSE, view.previousViewProjection.Data());
    m_impl->UniformMatrix4fv(m_impl->viewLocation, 1, GL_FALSE, view.view.Data());
    for (std::size_t cascade = 0; cascade < FrameView::kMaxShadowCascades; ++cascade)
    {
        m_impl->UniformMatrix4fv(m_impl->shadowViewProjectionLocations[cascade], 1, GL_FALSE,
                                 view.shadowViewProjections[cascade].Data());
        m_impl->Uniform1f(m_impl->shadowCascadeSplitLocations[cascade], view.shadowCascadeSplits[cascade]);
        m_impl->Uniform1i(m_impl->shadowMapLocations[cascade], static_cast<GLint>(8 + cascade));
        m_impl->ActiveTexture(GL_TEXTURE0 + 8 + static_cast<GLenum>(cascade));
        glBindTexture(GL_TEXTURE_2D, m_impl->shadowDepths[cascade]);
    }
    m_impl->Uniform1i(m_impl->lightCountLocation, view.lightCount);
    std::vector<float> lightData;
    lightData.reserve(static_cast<std::size_t>(view.lightCount) * 16);
    for (int index = 0; index < view.lightCount && index < static_cast<int>(FrameView::kMaxLights); ++index)
    {
        const auto& light = view.lights[index];
        lightData.insert(lightData.end(), {light.position.x, light.position.y, light.position.z,
                                           static_cast<float>(light.type), light.direction.x, light.direction.y,
                                           light.direction.z, light.range, light.color.x, light.color.y, light.color.z,
                                           light.intensity, light.innerConeCosine, light.outerConeCosine, 0.0f, 0.0f});
    }
    m_impl->BindBuffer(0x8C2A, m_impl->lightDataBuffer);
    m_impl->BufferData(0x8C2A, static_cast<GLsizeiptr>(lightData.size() * sizeof(float)), lightData.data(),
                       GL_DYNAMIC_DRAW);
    m_impl->ActiveTexture(GL_TEXTURE14);
    glBindTexture(0x8C2A, m_impl->lightDataTexture);
    m_impl->TexBuffer(0x8C2A, 0x8814, m_impl->lightDataBuffer);
    m_impl->Uniform1i(m_impl->lightDataLocation, 14);
    const auto& clusters = view.clusteredLights;
    std::vector<std::uint32_t> clusterData;
    clusterData.reserve(clusters.offsets.size() * 2 + clusters.lightIndices.size());
    for (std::size_t index = 0; index < clusters.offsets.size(); ++index)
    {
        clusterData.push_back(clusters.offsets[index]);
        clusterData.push_back(clusters.counts[index]);
    }
    clusterData.insert(clusterData.end(), clusters.lightIndices.begin(), clusters.lightIndices.end());
    m_impl->BindBuffer(0x8C2A, m_impl->clusterDataBuffer);
    m_impl->BufferData(0x8C2A, static_cast<GLsizeiptr>(clusterData.size() * sizeof(std::uint32_t)), clusterData.data(),
                       GL_DYNAMIC_DRAW);
    m_impl->ActiveTexture(GL_TEXTURE15);
    glBindTexture(0x8C2A, m_impl->clusterDataTexture);
    m_impl->TexBuffer(0x8C2A, 0x8236, m_impl->clusterDataBuffer);
    m_impl->Uniform1i(m_impl->clusterDataLocation, 15);
    m_impl->Uniform3i(m_impl->clusterDimensionsLocation, static_cast<GLint>(clusters.tilesX),
                      static_cast<GLint>(clusters.tilesY), static_cast<GLint>(clusters.slicesZ));
    m_impl->Uniform2f(m_impl->clusterDepthRangeLocation, clusters.nearPlane, clusters.farPlane);
    const Vec2 viewport = getViewportSize();
    m_impl->Uniform2f(m_impl->clusterViewportLocation, viewport.x, viewport.y);
    m_impl->Uniform3f(m_impl->cameraPositionLocation, view.cameraPosition.x, view.cameraPosition.y,
                      view.cameraPosition.z);
    m_impl->Uniform1i(m_impl->GetUniformLocation(m_impl->program, "uViewportRenderMode"),
                      static_cast<int>(view.renderMode));
    m_impl->Uniform1i(m_impl->textureLocation, 0);
    m_impl->ActiveTexture(GL_TEXTURE0);
}

// 天空在几何体之前写入 HDR 目标；随后网格的深度测试和颜色写入会自然覆盖它。
void SdlGlRenderDevice::drawSkybox()
{
    if (!m_impl || m_impl->view.renderMode == ViewportRenderMode::Wireframe || !m_impl->view.environmentSky ||
        !m_impl->view.environmentSky->isReady())
        return;
    const GLuint skyTexture = m_impl->getOrCreateTexture(m_impl->view.environmentSky, false);
    if (!skyTexture)
        return;
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    m_impl->UseProgram(m_impl->skyProgram);
    m_impl->UniformMatrix4fv(m_impl->skyProjectionLocation, 1, GL_FALSE, m_impl->view.projection.Data());
    m_impl->UniformMatrix4fv(m_impl->skyViewLocation, 1, GL_FALSE, m_impl->view.view.Data());
    m_impl->ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, skyTexture);
    m_impl->Uniform1i(m_impl->skyEnvironmentLocation, 0);
    m_impl->BindVertexArray(m_impl->fullScreenVao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    ++m_impl->submittedDraws;
    m_impl->BindVertexArray(0);
    m_impl->ActiveTexture(GL_TEXTURE0);
    m_impl->UseProgram(m_impl->program);
    glEnable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
}

void SdlGlRenderDevice::draw(const RenderItem& item)
{
    const ScopedViewportWireframe wireframe(m_impl->view.renderMode);
    if (item.materialProxy && item.materialProxy->legacyShaderPath.empty())
    {
        const auto geometry = item.skinMatrices.empty() ? MaterialGeometry::Static : MaterialGeometry::Skinned;
        if (!m_impl->bindCompiledMaterial(item, m_impl->deferred.active ? MaterialPass::GBuffer : MaterialPass::Base,
                                          geometry))
            return;
        const auto* compiledMesh = m_impl->getOrCreateMesh(item.mesh);
        if (!compiledMesh)
            return;
        m_impl->BindVertexArray(compiledMesh->vao);
        glDrawElements(GL_TRIANGLES, compiledMesh->indexCount, GL_UNSIGNED_INT, nullptr);
        ++m_impl->submittedDraws;
        m_impl->BindVertexArray(0);
        return;
    }
    m_impl->UseProgram(m_impl->program);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    if (item.materialProxy ? item.materialProxy->state.blendMode == MaterialBlendMode::Alpha : item.transparent)
    {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
    }
    else
    {
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
    }
    const auto* mesh = m_impl->getOrCreateMesh(item.mesh);
    if (!mesh)
        return;
    const Mat4 mvp = m_impl->view.projection * m_impl->view.view * item.model;
    auto color = m_impl->effectiveNumeric(item, "BaseColor",
                                          item.material ? item.material->getBaseColor() : Vec4{.3f, .7f, 1, 1});
    color.w *= m_impl->effectiveNumeric(item, "Opacity", {1, 0, 0, 0}).x;
    const float metallic =
        m_impl->effectiveNumeric(item, "Metallic", {item.material ? item.material->getMetallic() : 0, 0, 0, 0}).x;
    const float roughness =
        m_impl->effectiveNumeric(item, "Roughness", {item.material ? item.material->getRoughness() : .7f, 0, 0, 0}).x;
    const auto oldEmissive = item.material ? item.material->getEmissive() : Vec3{};
    const auto emissive = m_impl->effectiveNumeric(item, "Emissive", {oldEmissive.x, oldEmissive.y, oldEmissive.z, 0});
    m_impl->UniformMatrix4fv(m_impl->mvpLocation, 1, GL_FALSE, mvp.Data());
    m_impl->Uniform1i(m_impl->instancedLocation, 0);
    std::array<Mat4, 64> identityBones;
    for (auto& bone : identityBones)
        bone = Mat4::identity();
    for (std::size_t index = 0; index < item.skinMatrices.size() && index < identityBones.size(); ++index)
        identityBones[index] = item.skinMatrices[index];
    m_impl->UniformMatrix4fv(m_impl->bonesLocation, static_cast<GLsizei>(identityBones.size()), GL_FALSE,
                             identityBones[0].Data());
    m_impl->UniformMatrix4fv(m_impl->modelLocation, 1, GL_FALSE, item.model.Data());
    m_impl->UniformMatrix4fv(m_impl->previousModelLocation, 1, GL_FALSE, item.previousModel.Data());
    m_impl->Uniform4f(m_impl->baseColorLocation, color.x, color.y, color.z, color.w);
    m_impl->Uniform1f(m_impl->metallicLocation, metallic);
    m_impl->Uniform1f(m_impl->roughnessLocation, roughness);
    m_impl->Uniform3f(m_impl->emissiveLocation, emissive.x, emissive.y, emissive.z);
    m_impl->uploadMaterialParameters(item.material, item.materialProxy.get());
    auto bindTexture = [&](const std::shared_ptr<TextureResource>& resource, const int unit, const bool srgb,
                           const GLint samplerLocation, const GLint enabledLocation)
    {
        const GLuint texture = m_impl->legacyTexture(item, resource, unit, srgb);
        m_impl->ActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, texture);
        m_impl->Uniform1i(samplerLocation, unit);
        m_impl->Uniform1i(enabledLocation, texture != 0 ? 1 : 0);
    };
    bindTexture(item.texture, 0, true, m_impl->textureLocation, m_impl->hasTextureLocation);
    bindTexture(item.normalTexture, 2, false, m_impl->normalTextureLocation, m_impl->hasNormalTextureLocation);
    bindTexture(item.metallicTexture, 3, false, m_impl->metallicTextureLocation, m_impl->hasMetallicTextureLocation);
    bindTexture(item.roughnessTexture, 4, false, m_impl->roughnessTextureLocation, m_impl->hasRoughnessTextureLocation);
    bindTexture(item.aoTexture, 5, false, m_impl->aoTextureLocation, m_impl->hasAoTextureLocation);
    bindTexture(item.emissiveTexture, 6, true, m_impl->emissiveTextureLocation, m_impl->hasEmissiveTextureLocation);
    bindTexture(item.packedTexture, 7, false, m_impl->packedTextureLocation, m_impl->hasPackedTextureLocation);
    m_impl->Uniform1i(
        m_impl->packedLayoutRmaLocation,
        m_impl->effectiveNumeric(
                  item, "PackedLayout",
                  {item.material && item.material->GetPackedTextureLayout() == "RMA" ? 1.f : 0.f, 0, 0, 0})
                    .x > .5f
            ? 1
            : 0);
    const auto irradiance =
        m_impl->view.environmentIrradiance ? m_impl->view.environmentIrradiance : m_impl->view.environmentTexture;
    const auto prefilter =
        m_impl->view.environmentPrefilter ? m_impl->view.environmentPrefilter : m_impl->view.environmentTexture;
    bindTexture(irradiance, 11, false, m_impl->environmentIrradianceLocation, -1);
    bindTexture(prefilter, 12, false, m_impl->environmentPrefilterLocation, -1);
    bindTexture(m_impl->view.environmentBrdfLut, 13, false, m_impl->environmentBrdfLocation, -1);
    m_impl->Uniform1i(m_impl->hasEnvironmentLocation, irradiance && prefilter && m_impl->view.environmentBrdfLut &&
                                                              irradiance->isReady() && prefilter->isReady() &&
                                                              m_impl->view.environmentBrdfLut->isReady()
                                                          ? 1
                                                          : 0);
    m_impl->ActiveTexture(GL_TEXTURE0);
    m_impl->BindVertexArray(mesh->vao);
    if (m_impl->indirectDrawSupported)
    {
        const std::uint32_t command[5] = {static_cast<std::uint32_t>(mesh->indexCount), 1, 0, 0, 0};
        m_impl->BindBuffer(0x8F3F, mesh->indirectBuffer);
        m_impl->BufferData(0x8F3F, sizeof(command), command, GL_STREAM_DRAW);
        m_impl->DrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr);
        ++m_impl->submittedDraws;
        m_impl->BindBuffer(0x8F3F, 0);
    }
    else
    {
        glDrawElements(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr);
        ++m_impl->submittedDraws;
    }
    m_impl->BindVertexArray(0);
}

// 只有网格与材质布局兼容的项目才可合批；实例矩阵和上一帧矩阵同时上传以生成运动矢量。
void SdlGlRenderDevice::drawInstanced(const std::vector<RenderItem>& items)
{
    const ScopedViewportWireframe wireframe(m_impl->view.renderMode);
    if (items.empty())
        return;
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    if (items.front().materialProxy && items.front().materialProxy->legacyShaderPath.empty())
        if (!m_impl->bindCompiledMaterial(items.front(),
                                          m_impl->deferred.active ? MaterialPass::GBuffer : MaterialPass::Base,
                                          MaterialGeometry::Instanced))
            return;
    auto* mesh = const_cast<Impl::GpuMesh*>(m_impl->getOrCreateMesh(items.front().mesh));
    if (!mesh)
        return;
    std::vector<Mat4> models;
    std::vector<Mat4> previousModels;
    models.reserve(items.size());
    previousModels.reserve(items.size());
    for (const auto& item : items)
    {
        models.push_back(item.model);
        previousModels.push_back(item.previousModel);
    }
    m_impl->BindVertexArray(mesh->vao);
    bool gpuCulled = false;
    if (m_impl->computeCullingSupported && m_impl->gpuCullProgram)
    {
        struct CullInput
        {
            Mat4 model;
            Mat4 previousModel;
            float boundsMin[4];
            float boundsMax[4];
        };
        std::vector<CullInput> inputs;
        inputs.reserve(items.size());
        for (const auto& item : items)
        {
            const Vec3 minimum = item.worldBounds.minimum, maximum = item.worldBounds.maximum;
            inputs.push_back({item.model,
                              item.previousModel,
                              {minimum.x, minimum.y, minimum.z, 0},
                              {maximum.x, maximum.y, maximum.z, 0}});
        }
        const std::uint32_t command[5] = {static_cast<std::uint32_t>(mesh->indexCount), 0, 0, 0, 0};
        m_impl->BindBuffer(0x90D2, mesh->cullInputBuffer);
        m_impl->BufferData(0x90D2, static_cast<GLsizeiptr>(inputs.size() * sizeof(CullInput)), inputs.data(),
                           GL_STREAM_DRAW);
        m_impl->BindBuffer(0x90D2, mesh->instanceBuffer);
        m_impl->BufferData(0x90D2, static_cast<GLsizeiptr>(models.size() * sizeof(Mat4)), nullptr, GL_STREAM_DRAW);
        m_impl->BindBuffer(0x90D2, mesh->previousInstanceBuffer);
        m_impl->BufferData(0x90D2, static_cast<GLsizeiptr>(previousModels.size() * sizeof(Mat4)), nullptr,
                           GL_STREAM_DRAW);
        m_impl->BindBuffer(0x8F3F, mesh->indirectBuffer);
        m_impl->BufferData(0x8F3F, sizeof(command), command, GL_STREAM_DRAW);
        m_impl->BindBufferBase(0x90D2, 0, mesh->cullInputBuffer);
        m_impl->BindBufferBase(0x90D2, 1, mesh->instanceBuffer);
        m_impl->BindBufferBase(0x90D2, 2, mesh->previousInstanceBuffer);
        m_impl->BindBufferBase(0x90D2, 3, mesh->indirectBuffer);
        m_impl->UseProgram(m_impl->gpuCullProgram);
        m_impl->UniformMatrix4fv(m_impl->gpuCullPreviousViewProjectionLocation, 1, GL_FALSE,
                                 m_impl->view.previousViewProjection.Data());
        m_impl->Uniform1ui(m_impl->gpuCullInputCountLocation, static_cast<GLuint>(inputs.size()));
        m_impl->Uniform1i(m_impl->gpuCullHzbValidLocation,
                          m_impl->hzbReady && m_impl->view.occlusionHistoryValid &&
                                  !m_impl->view.resetTemporalHistory ? 1 : 0);
        const int hzbCount =
            static_cast<int>(std::min<std::size_t>(m_impl->hzbTextures.size(), m_impl->gpuCullHzbLocations.size()));
        m_impl->Uniform1i(m_impl->gpuCullHzbCountLocation, hzbCount);
        for (int index = 0; index < hzbCount; ++index)
        {
            m_impl->ActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
            glBindTexture(GL_TEXTURE_2D, m_impl->hzbTextures[index]);
            m_impl->Uniform1i(m_impl->gpuCullHzbLocations[index], index);
        }
        m_impl->DispatchCompute(static_cast<GLuint>((inputs.size() + 63) / 64), 1, 1);
        m_impl->MemoryBarrier(0x00000001 | 0x00000040 | 0x00002000);
        m_impl->UseProgram(m_impl->program);
        for (std::size_t cascade = 0; cascade < FrameView::kMaxShadowCascades; ++cascade)
        {
            m_impl->ActiveTexture(GL_TEXTURE0 + 8 + static_cast<GLenum>(cascade));
            glBindTexture(GL_TEXTURE_2D, m_impl->shadowDepths[cascade]);
        }
        gpuCulled = true;
    }
    else
    {
        m_impl->BindBuffer(GL_ARRAY_BUFFER, mesh->instanceBuffer);
        m_impl->BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(models.size() * sizeof(Mat4)), models.data(),
                           GL_DYNAMIC_DRAW);
        m_impl->BindBuffer(GL_ARRAY_BUFFER, mesh->previousInstanceBuffer);
        m_impl->BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(previousModels.size() * sizeof(Mat4)),
                           previousModels.data(), GL_DYNAMIC_DRAW);
    }
    if (items.front().materialProxy && items.front().materialProxy->legacyShaderPath.empty())
    {
        // Compute culling changes program and texture bindings; restore the complete material/frame bindings.
        if (!m_impl->bindCompiledMaterial(items.front(),
                                          m_impl->deferred.active ? MaterialPass::GBuffer : MaterialPass::Base,
                                          MaterialGeometry::Instanced))
        {
            m_impl->BindVertexArray(0);
            return;
        }
        m_impl->BindVertexArray(mesh->vao);
        if (gpuCulled)
        {
            m_impl->BindBuffer(0x8F3F, mesh->indirectBuffer);
            m_impl->DrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr);
            ++m_impl->submittedDraws;
            m_impl->BindBuffer(0x8F3F, 0);
        }
        else
        {
            m_impl->DrawElementsInstanced(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr,
                                          static_cast<GLsizei>(models.size()));
            ++m_impl->submittedDraws;
        }
        m_impl->BindVertexArray(0);
        return;
    }
    m_impl->UseProgram(m_impl->program);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    m_impl->Uniform1i(m_impl->instancedLocation, 1);
    m_impl->UniformMatrix4fv(m_impl->modelLocation, 1, GL_FALSE, Mat4::identity().Data());
    m_impl->UniformMatrix4fv(m_impl->previousModelLocation, 1, GL_FALSE, Mat4::identity().Data());
    std::array<Mat4, 64> identityBones;
    for (auto& bone : identityBones)
        bone = Mat4::identity();
    m_impl->UniformMatrix4fv(m_impl->bonesLocation, static_cast<GLsizei>(identityBones.size()), GL_FALSE,
                             identityBones[0].Data());
    const auto& first = items.front();
    auto color = m_impl->effectiveNumeric(first, "BaseColor",
                                          first.material ? first.material->getBaseColor() : Vec4{.3f, .7f, 1, 1});
    color.w *= m_impl->effectiveNumeric(first, "Opacity", {1, 0, 0, 0}).x;
    const auto oldEmissive = first.material ? first.material->getEmissive() : Vec3{};
    const auto emissive = m_impl->effectiveNumeric(first, "Emissive", {oldEmissive.x, oldEmissive.y, oldEmissive.z, 0});
    m_impl->Uniform4f(m_impl->baseColorLocation, color.x, color.y, color.z, color.w);
    m_impl->Uniform1f(
        m_impl->metallicLocation,
        m_impl->effectiveNumeric(first, "Metallic", {first.material ? first.material->getMetallic() : 0, 0, 0, 0}).x);
    m_impl->Uniform1f(
        m_impl->roughnessLocation,
        m_impl->effectiveNumeric(first, "Roughness", {first.material ? first.material->getRoughness() : .7f, 0, 0, 0})
            .x);
    m_impl->Uniform3f(m_impl->emissiveLocation, emissive.x, emissive.y, emissive.z);
    m_impl->uploadMaterialParameters(first.material, first.materialProxy.get());
    const auto bindTexture = [&](const std::shared_ptr<TextureResource>& resource, const int unit, const bool srgb,
                                 const GLint samplerLocation, const GLint enabledLocation)
    {
        const GLuint texture = m_impl->legacyTexture(first, resource, unit, srgb);
        m_impl->ActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, texture);
        m_impl->Uniform1i(samplerLocation, unit);
        m_impl->Uniform1i(enabledLocation, texture != 0 ? 1 : 0);
    };
    bindTexture(first.texture, 0, true, m_impl->textureLocation, m_impl->hasTextureLocation);
    bindTexture(first.normalTexture, 2, false, m_impl->normalTextureLocation, m_impl->hasNormalTextureLocation);
    bindTexture(first.metallicTexture, 3, false, m_impl->metallicTextureLocation, m_impl->hasMetallicTextureLocation);
    bindTexture(first.roughnessTexture, 4, false, m_impl->roughnessTextureLocation,
                m_impl->hasRoughnessTextureLocation);
    bindTexture(first.aoTexture, 5, false, m_impl->aoTextureLocation, m_impl->hasAoTextureLocation);
    bindTexture(first.emissiveTexture, 6, true, m_impl->emissiveTextureLocation, m_impl->hasEmissiveTextureLocation);
    bindTexture(first.packedTexture, 7, false, m_impl->packedTextureLocation, m_impl->hasPackedTextureLocation);
    m_impl->Uniform1i(
        m_impl->packedLayoutRmaLocation,
        m_impl->effectiveNumeric(
                  first, "PackedLayout",
                  {first.material && first.material->GetPackedTextureLayout() == "RMA" ? 1.f : 0.f, 0, 0, 0})
                    .x > .5f
            ? 1
            : 0);
    const auto irradiance =
        m_impl->view.environmentIrradiance ? m_impl->view.environmentIrradiance : m_impl->view.environmentTexture;
    const auto prefilter =
        m_impl->view.environmentPrefilter ? m_impl->view.environmentPrefilter : m_impl->view.environmentTexture;
    bindTexture(irradiance, 11, false, m_impl->environmentIrradianceLocation, -1);
    bindTexture(prefilter, 12, false, m_impl->environmentPrefilterLocation, -1);
    bindTexture(m_impl->view.environmentBrdfLut, 13, false, m_impl->environmentBrdfLocation, -1);
    m_impl->Uniform1i(m_impl->hasEnvironmentLocation, irradiance && prefilter && m_impl->view.environmentBrdfLut &&
                                                              irradiance->isReady() && prefilter->isReady() &&
                                                              m_impl->view.environmentBrdfLut->isReady()
                                                          ? 1
                                                          : 0);
    if (m_impl->indirectDrawSupported)
    {
        if (!gpuCulled)
        {
            const std::uint32_t command[5] = {static_cast<std::uint32_t>(mesh->indexCount),
                                              static_cast<std::uint32_t>(models.size()), 0, 0, 0};
            m_impl->BindBuffer(0x8F3F, mesh->indirectBuffer);
            m_impl->BufferData(0x8F3F, sizeof(command), command, GL_STREAM_DRAW);
        }
        else
            m_impl->BindBuffer(0x8F3F, mesh->indirectBuffer);
        m_impl->DrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr);
        ++m_impl->submittedDraws;
        m_impl->BindBuffer(0x8F3F, 0);
    }
    else
    {
        m_impl->DrawElementsInstanced(GL_TRIANGLES, mesh->indexCount, GL_UNSIGNED_INT, nullptr,
                                      static_cast<GLsizei>(models.size()));
        ++m_impl->submittedDraws;
    }
    m_impl->BindVertexArray(0);
    m_impl->ActiveTexture(GL_TEXTURE0);
}

void SdlGlRenderDevice::drawParticles(const std::vector<Particle>& particles)
{
    if (!m_impl || particles.empty())
        return;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    m_impl->UseProgram(m_impl->particleProgram);
    m_impl->UniformMatrix4fv(m_impl->particleViewLocation, 1, GL_FALSE, m_impl->view.view.Data());
    m_impl->UniformMatrix4fv(m_impl->particleProjectionLocation, 1, GL_FALSE, m_impl->view.projection.Data());
    m_impl->Uniform2f(m_impl->particleJitterVelocityLocation, m_impl->historyJitter.x - m_impl->view.temporalJitter.x,
                     m_impl->historyJitter.y - m_impl->view.temporalJitter.y);
    struct GpuParticleInstance
    {
        float positionSize[4];
        float color[4];
        float uvRect[4];
    };
    std::unordered_map<std::string, std::vector<GpuParticleInstance>> batches;
    for (const auto& particle : particles)
    {
        const float columns = static_cast<float>(std::max<std::uint16_t>(1, particle.flipbookColumns));
        const float rows = static_cast<float>(std::max<std::uint16_t>(1, particle.flipbookRows));
        const float column =
            static_cast<float>(particle.flipbookFrame % std::max<std::uint16_t>(1, particle.flipbookColumns));
        const float row =
            static_cast<float>(particle.flipbookFrame / std::max<std::uint16_t>(1, particle.flipbookColumns));
        batches[particle.texturePath].push_back(
            {{particle.position.x, particle.position.y, particle.position.z, std::max(0.001f, particle.size)},
             {particle.color.x, particle.color.y, particle.color.z, particle.color.w},
             {column / columns, row / rows, (column + 1.0f) / columns, (row + 1.0f) / rows}});
    }
    m_impl->BindVertexArray(m_impl->fullScreenVao);
    for (const auto& batch : batches)
    {
        const GLuint texture = batch.first.empty() ? 0 : m_impl->getOrCreateUiTexture(batch.first);
        m_impl->ActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        m_impl->Uniform1i(m_impl->particleTextureLocation, 0);
        m_impl->Uniform1i(m_impl->particleHasTextureLocation, texture ? 1 : 0);
        m_impl->BindBuffer(GL_ARRAY_BUFFER, m_impl->particleInstanceBuffer);
        m_impl->BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(batch.second.size() * sizeof(GpuParticleInstance)),
                           batch.second.data(), GL_STREAM_DRAW);
        m_impl->DrawArraysInstanced(GL_TRIANGLES, 0, 6, static_cast<GLsizei>(batch.second.size()));
        ++m_impl->submittedDraws;
    }
    m_impl->BindVertexArray(0);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
}

void SdlGlRenderDevice::drawGpuParticles(const std::vector<GpuParticleEmitter>& emitters)
{
    if (!m_impl || emitters.empty())
        return;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    m_impl->UseProgram(m_impl->gpuParticleProgram);
    m_impl->UniformMatrix4fv(m_impl->gpuParticleViewLocation, 1, GL_FALSE, m_impl->view.view.Data());
    m_impl->UniformMatrix4fv(m_impl->gpuParticleProjectionLocation, 1, GL_FALSE, m_impl->view.projection.Data());
    m_impl->Uniform2f(m_impl->gpuParticleJitterVelocityLocation, m_impl->historyJitter.x - m_impl->view.temporalJitter.x,
                     m_impl->historyJitter.y - m_impl->view.temporalJitter.y);
    m_impl->BindVertexArray(m_impl->fullScreenVao);
    for (const auto& emitter : emitters)
    {
        const auto& settings = emitter.settings;
        if (settings.maximumParticles == 0 || settings.emissionRate <= 0.0f)
            continue;
        m_impl->Uniform3f(m_impl->gpuEmitterPositionLocation, emitter.position.x, emitter.position.y,
                          emitter.position.z);
        m_impl->Uniform3f(m_impl->gpuEmitterGravityLocation, settings.gravity.x, settings.gravity.y,
                          settings.gravity.z);
        m_impl->Uniform4f(m_impl->gpuEmitterStartColorLocation, settings.startColor.x, settings.startColor.y,
                          settings.startColor.z, settings.startColor.w);
        m_impl->Uniform4f(m_impl->gpuEmitterEndColorLocation, settings.endColor.x, settings.endColor.y,
                          settings.endColor.z, settings.endColor.w);
        m_impl->Uniform4f(m_impl->gpuEmitterParamsLocation, settings.emissionRate, settings.lifetime, settings.speed,
                          settings.spread);
        m_impl->Uniform4f(m_impl->gpuEmitterFlipbookLocation,
                          static_cast<float>(std::max<std::uint16_t>(1, settings.flipbookColumns)),
                          static_cast<float>(std::max<std::uint16_t>(1, settings.flipbookRows)), settings.startSize,
                          settings.endSize);
        m_impl->Uniform1f(m_impl->gpuEmitterTimeLocation, emitter.elapsedTime);
        m_impl->Uniform1f(m_impl->gpuEmitterCapacityLocation, static_cast<float>(settings.maximumParticles));
        m_impl->Uniform1f(m_impl->gpuEmitterFpsLocation,
                          settings.flipbookFramesPerSecond * (settings.flipbookLooping ? 1.0f : -1.0f));
        const GLuint texture = settings.texturePath.empty() ? 0 : m_impl->getOrCreateUiTexture(settings.texturePath);
        m_impl->ActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        m_impl->Uniform1i(m_impl->gpuParticleTextureLocation, 0);
        m_impl->Uniform1i(m_impl->gpuParticleHasTextureLocation, texture ? 1 : 0);
        m_impl->DrawArraysInstanced(GL_TRIANGLES, 0, 6,
                                    static_cast<GLsizei>(std::min<std::size_t>(settings.maximumParticles, 1'000'000)));
        ++m_impl->submittedDraws;
    }
    m_impl->BindVertexArray(0);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
}

// 后处理显式 ping-pong 颜色目标，禁止同一通道同时采样和写入同一纹理造成未定义反馈。
void SdlGlRenderDevice::executePostProcess(const PostProcessPass pass)
{
    runPostProcess(pass, false);
}

void SdlGlRenderDevice::executeGtao(bool reuseBloomBase)
{
    runPostProcess(PostProcessPass::Gtao, reuseBloomBase);
}

void SdlGlRenderDevice::runPostProcess(PostProcessPass pass, bool reuseBloomBase)
{
    if (!m_impl || !m_impl->sceneTargetEnabled || !m_impl->postFramebuffer)
        return;
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    m_impl->BindVertexArray(m_impl->fullScreenVao);
    const auto attach = [&](const GLuint texture, const int width, const int height, const GLuint framebuffer = 0)
    {
        m_impl->BindFramebuffer(GL_FRAMEBUFFER, framebuffer ? framebuffer : m_impl->postFramebuffer);
        m_impl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        const GLenum attachment = GL_COLOR_ATTACHMENT0;
        m_impl->DrawBuffers(1, &attachment);
        glViewport(0, 0, width, height);
    };
    const auto bindTexture = [&](const int unit, const GLuint texture, const GLint location)
    {
        m_impl->ActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, texture);
        m_impl->Uniform1i(location, unit);
    };

    if (pass == PostProcessPass::HierarchicalDepth)
    {
        m_impl->UseProgram(m_impl->hzbProgram);
        int sourceWidth = m_impl->sceneWidth, sourceHeight = m_impl->sceneHeight;
        GLuint source = m_impl->sceneDepth;
        for (std::size_t level = 0; level < m_impl->hzbTextures.size(); ++level)
        {
            const int width = std::max(1, (sourceWidth + 1) / 2), height = std::max(1, (sourceHeight + 1) / 2);
            attach(m_impl->hzbTextures[level], width, height);
            bindTexture(0, source, m_impl->hzbSourceLocation);
            m_impl->Uniform2f(m_impl->hzbSourceTexelLocation, 1.0f / std::max(1, sourceWidth),
                              1.0f / std::max(1, sourceHeight));
            glDrawArrays(GL_TRIANGLES, 0, 3);
            ++m_impl->submittedDraws;
            source = m_impl->hzbTextures[level];
            sourceWidth = width;
            sourceHeight = height;
        }
        m_impl->hzbReady = !m_impl->hzbTextures.empty();
    }
    else if (pass == PostProcessPass::Gtao)
    {
        const int width = std::max(1, m_impl->sceneWidth / 2), height = std::max(1, m_impl->sceneHeight / 2);
        attach(m_impl->gtaoTexture, width, height);
        if (!m_impl->gtaoEnabled || m_impl->view.renderMode != ViewportRenderMode::Lit)
        {
            glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        else
        {
            // The filter uses texelFetch, so Bloom's linear sampler does not change its inputs.
            if (!reuseBloomBase && !m_impl->gtaoRawTexture)
                Impl::createTexture(m_impl->gtaoRawTexture, GL_RGBA16F, width, height, GL_RGBA, GL_FLOAT, GL_NEAREST);
            const GLuint scratch = reuseBloomBase ? m_impl->bloomTextures.front() : m_impl->gtaoRawTexture;
            attach(scratch, width, height);
            m_impl->UseProgram(m_impl->gtaoProgram);
            bindTexture(0, m_impl->sceneDepth, m_impl->gtaoDepthLocation);
            m_impl->Uniform2f(m_impl->gtaoInverseResolutionLocation, 1.0f / std::max(1, m_impl->sceneWidth),
                              1.0f / std::max(1, m_impl->sceneHeight));
            const Mat4 inverseProjection = inversePerspective(m_impl->view.projection);
            m_impl->UniformMatrix4fv(m_impl->gtaoInverseProjectionLocation, 1, GL_FALSE, inverseProjection.Data());
            glDrawArrays(GL_TRIANGLES, 0, 3);
            ++m_impl->submittedDraws;
            attach(m_impl->gtaoTexture, width, height);
            m_impl->UseProgram(m_impl->gtaoFilterProgram);
            bindTexture(0, scratch, m_impl->gtaoFilterSourceLocation);
            bindTexture(1, m_impl->sceneDepth, m_impl->gtaoFilterDepthLocation);
            m_impl->UniformMatrix4fv(m_impl->gtaoFilterInverseProjectionLocation, 1, GL_FALSE,
                                     inverseProjection.Data());
            glDrawArrays(GL_TRIANGLES, 0, 3);
            ++m_impl->submittedDraws;
        }
    }
    else if (pass == PostProcessPass::Bloom)
    {
        int sourceWidth = m_impl->sceneWidth, sourceHeight = m_impl->sceneHeight;
        GLuint source = m_impl->sceneHdrColor;
        m_impl->UseProgram(m_impl->bloomProgram);
        for (std::size_t level = 0; level < m_impl->bloomTextures.size(); ++level)
        {
            const int width = std::max(1, sourceWidth / 2), height = std::max(1, sourceHeight / 2);
            attach(m_impl->bloomTextures[level], width, height);
            if (!m_impl->bloomEnabled || m_impl->view.renderMode != ViewportRenderMode::Lit)
            {
                glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            else
            {
                bindTexture(0, source, m_impl->bloomSourceLocation);
                m_impl->Uniform2f(m_impl->bloomSourceTexelLocation, 1.0f / std::max(1, sourceWidth),
                                  1.0f / std::max(1, sourceHeight));
                m_impl->Uniform1i(m_impl->bloomExtractLocation, level == 0 ? 1 : 0);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                ++m_impl->submittedDraws;
            }
            source = m_impl->bloomTextures[level];
            sourceWidth = width;
            sourceHeight = height;
        }
    }
    else if (pass == PostProcessPass::TemporalResolve)
    {
        const int writeIndex = 1 - m_impl->temporalTextureIndex;
        attach(m_impl->taaTextures[writeIndex], m_impl->sceneWidth, m_impl->sceneHeight);
        m_impl->FramebufferTexture2D(GL_FRAMEBUFFER, 0x8CE1, GL_TEXTURE_2D, m_impl->taaDepthTextures[writeIndex], 0);
        const GLenum temporalAttachments[] = {GL_COLOR_ATTACHMENT0, 0x8CE1};
        m_impl->DrawBuffers(2, temporalAttachments);
        m_impl->UseProgram(m_impl->taaProgram);
        bindTexture(0, m_impl->sceneHdrColor, m_impl->taaSceneLocation);
        bindTexture(1, m_impl->sceneVelocity, m_impl->taaVelocityLocation);
        bindTexture(2, m_impl->taaTextures[m_impl->temporalTextureIndex], m_impl->taaHistoryLocation);
        bindTexture(3, m_impl->gtaoTexture, m_impl->taaGtaoLocation);
        bindTexture(11, m_impl->sceneAmbient, m_impl->taaAmbientLocation);
        bindTexture(9, m_impl->sceneDepth, m_impl->taaDepthLocation);
        bindTexture(10, m_impl->taaDepthTextures[m_impl->temporalTextureIndex], m_impl->taaHistoryDepthLocation);
        const Mat4 reprojectDepth = m_impl->view.previousViewProjection * inverseCameraViewProjection(m_impl->view);
        m_impl->UniformMatrix4fv(m_impl->taaReprojectDepthLocation, 1, GL_FALSE, reprojectDepth.Data());
        m_impl->Uniform2f(m_impl->taaDepthRangeLocation, m_impl->view.clusteredLights.nearPlane,
                          m_impl->view.clusteredLights.farPlane);
        for (std::size_t index = 0; index < m_impl->bloomTextures.size(); ++index)
            bindTexture(static_cast<int>(4 + index), m_impl->bloomTextures[index], m_impl->taaBloomLocations[index]);
        m_impl->Uniform2f(m_impl->taaInverseResolutionLocation, 1.0f / std::max(1, m_impl->sceneWidth),
                          1.0f / std::max(1, m_impl->sceneHeight));
        m_impl->Uniform2f(m_impl->taaJitterDeltaLocation, m_impl->view.temporalJitter.x - m_impl->historyJitter.x,
                         m_impl->view.temporalJitter.y - m_impl->historyJitter.y);
        m_impl->Uniform1i(m_impl->taaHistoryValidLocation, m_impl->historyValid ? 1 : 0);
        m_impl->Uniform1i(m_impl->taaEnabledLocation,
                          m_impl->taaEnabled && m_impl->view.renderMode == ViewportRenderMode::Lit ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++m_impl->submittedDraws;
        m_impl->FramebufferTexture2D(GL_FRAMEBUFFER, 0x8CE1, GL_TEXTURE_2D, 0, 0);
        const GLenum colorAttachment = GL_COLOR_ATTACHMENT0;
        m_impl->DrawBuffers(1, &colorAttachment);
        m_impl->temporalTextureIndex = writeIndex;
        m_impl->historyJitter = m_impl->view.temporalJitter;
        m_impl->historyValid = true;
    }
    else if (pass == PostProcessPass::ToneMap)
    {
        attach(m_impl->sceneColor, m_impl->sceneWidth, m_impl->sceneHeight, m_impl->toneFramebuffer);
        m_impl->UseProgram(m_impl->toneProgram);
        bindTexture(0, m_impl->taaTextures[m_impl->temporalTextureIndex], m_impl->toneResolvedLocation);
        m_impl->Uniform1i(m_impl->GetUniformLocation(m_impl->toneProgram, "uViewportRenderMode"),
                          static_cast<int>(m_impl->view.renderMode));
        m_impl->Uniform1f(m_impl->exposureLocation, m_impl->exposure);
        m_impl->Uniform2f(m_impl->inverseResolutionLocation, 1.0f / std::max(1, m_impl->sceneWidth),
                          1.0f / std::max(1, m_impl->sceneHeight));
        m_impl->Uniform1i(m_impl->fxaaEnabledLocation, m_impl->fxaaEnabled ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++m_impl->submittedDraws;
    }
    else if (pass == PostProcessPass::Pixelate)
    {
        // 独立通道：读 ToneMap 结果写 retroTexture，present 时按开关选源。
        if (!m_impl->retroProgram || !m_impl->retroFramebuffer || !m_impl->retroTexture)
            return;
        attach(m_impl->retroTexture, m_impl->sceneWidth, m_impl->sceneHeight, m_impl->retroFramebuffer);
        m_impl->UseProgram(m_impl->retroProgram);
        bindTexture(0, m_impl->sceneColor, m_impl->retroSourceLocation);
        m_impl->Uniform2f(m_impl->retroResolutionLocation, static_cast<float>(m_impl->sceneWidth),
                          static_cast<float>(m_impl->sceneHeight));
        m_impl->Uniform1f(m_impl->retroBlockLocation, m_impl->retroBlockSize);
        m_impl->Uniform1f(m_impl->retroLevelsLocation, m_impl->retroColorLevels);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++m_impl->submittedDraws;
    }
    m_impl->BindVertexArray(0);
    m_impl->ActiveTexture(GL_TEXTURE0);
    glEnable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
}

void SdlGlRenderDevice::endFrame()
{
    m_impl->frameAwaitingPresent = true;
    if (m_impl->timerActive)
    {
        m_impl->EndQuery(GL_TIME_ELAPSED);
        m_impl->timerIssued[m_impl->timerIndex] = true;
        m_impl->timerIndex = (m_impl->timerIndex + 1) % 2;
        m_impl->timerActive = false;
    }
    if (!m_impl->sceneTargetEnabled)
        return;
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, 0);
    int width = 0, height = 0;
    SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
    glViewport(0, 0, width, height);
    glDepthMask(GL_TRUE);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.025f, 0.03f, 0.04f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (m_impl->presentSceneToWindow)
    {
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        m_impl->UseProgram(m_impl->presentProgram);
        m_impl->ActiveTexture(GL_TEXTURE0);
        // 与编辑器读取相同的最终输出，UI 已在后处理之后合成。
        glBindTexture(GL_TEXTURE_2D,
                      m_impl->retroEnabled && m_impl->retroTexture ? m_impl->retroTexture : m_impl->sceneColor);
        m_impl->Uniform1i(m_impl->presentSceneColorLocation, 0);
        m_impl->BindVertexArray(m_impl->fullScreenVao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++m_impl->submittedDraws;
        m_impl->BindVertexArray(0);
        glEnable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST);
    }
}
void SdlGlRenderDevice::drawUi(const std::vector<UIDrawCommand>& commands)
{
    if (!m_impl || !m_impl->window)
        return;
    int width = 0, height = 0;
    if (m_impl->sceneTargetEnabled)
    {
        width = m_impl->sceneWidth;
        height = m_impl->sceneHeight;
        const GLuint target =
            m_impl->retroEnabled && m_impl->retroTexture ? m_impl->retroFramebuffer : m_impl->toneFramebuffer;
        m_impl->BindFramebuffer(GL_FRAMEBUFFER, target);
    }
    else
    {
        m_impl->BindFramebuffer(GL_FRAMEBUFFER, 0);
        SDL_GL_GetDrawableSize(m_impl->window, &width, &height);
    }
    m_impl->glyphAtlas.beginFrame();
    std::vector<std::shared_ptr<const TextLayoutResult>> layouts;
    layouts.reserve(commands.size());
    for (const auto& command : commands)
    {
        auto layout = command.textLayout;
        if (!layout && !command.text.empty())
        {
            TextStyle style;
            style.size = std::max(1.0f, command.fontSize);
            style.font = command.font;
            layout = std::make_shared<TextLayoutResult>(TextLayout::shape(command.text, command.rect.width, style,
                                                                          TextDirection::Auto,
                                                                          command.type != UIWidgetType::InputField));
        }
        if (layout)
            for (const auto& glyph : layout->glyphs)
                m_impl->glyphAtlas.getGlyph(glyph.face, glyph.glyphId, glyph.style.size);
        layouts.push_back(std::move(layout));
    }
    m_impl->uploadFontPages();
    glViewport(0, 0, width, height);
    glDisable(GL_DEPTH_TEST);
    // UI 坐标向下递增，三角形朝向与 3D 剔除约定相反，因此绘制时关闭背面剔除。
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_SCISSOR_TEST);
    auto appendQuad = [](std::vector<Impl::UiVertex>& vertices, std::vector<std::uint32_t>& indices, const UIRect& rect,
                         const float u0, const float v0, const float u1, const float v1)
    {
        const std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
        vertices.push_back({{rect.x, rect.y}, {u0, v0}});
        vertices.push_back({{rect.x + rect.width, rect.y}, {u1, v0}});
        vertices.push_back({{rect.x + rect.width, rect.y + rect.height}, {u1, v1}});
        vertices.push_back({{rect.x, rect.y + rect.height}, {u0, v1}});
        indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    for (std::size_t commandIndex = 0; commandIndex < commands.size(); ++commandIndex)
    {
        const auto& command = commands[commandIndex];
        if (command.rect.width <= 0.0f || command.rect.height <= 0.0f)
            continue;
        const UIRect clip =
            command.clipRect.width > 0.0f && command.clipRect.height > 0.0f ? command.clipRect : command.rect;
        glScissor(static_cast<GLint>(clip.x), height - static_cast<GLint>(clip.y + clip.height),
                  static_cast<GLsizei>(clip.width), static_cast<GLsizei>(clip.height));
        if (command.type != UIWidgetType::Label)
        {
            std::vector<Impl::UiVertex> vertices;
            std::vector<std::uint32_t> indices;
            appendQuad(vertices, indices, command.rect, 0.0f, 0.0f, 1.0f, 1.0f);
            const GLuint image =
                command.type == UIWidgetType::Image ? m_impl->getOrCreateUiTexture(command.imagePath) : 0;
            m_impl->drawUiGeometry(vertices, indices, command.color, image, width, height);
        }
        const auto drawSolid = [&](const UIRect& rect, const Vec4& color)
        {
            if (rect.width <= 0 || rect.height <= 0)
                return;
            std::vector<Impl::UiVertex> vertices;
            std::vector<std::uint32_t> indices;
            appendQuad(vertices, indices, rect, 0, 0, 1, 1);
            m_impl->drawUiGeometry(vertices, indices, color, 0, width, height);
        };
        for (const auto& rect : command.selectionRects)
            drawSolid(rect, {0.16f, 0.38f, 0.72f, 0.8f});
        if (layouts[commandIndex] && command.type != UIWidgetType::Image && command.type != UIWidgetType::Panel &&
            command.type != UIWidgetType::ProgressBar)
        {
            const auto& layout = *layouts[commandIndex];
            const float originX = command.rect.x + command.textOffset.x;
            const float originY =
                command.rect.y + command.textOffset.y + std::max(0.0f, (command.rect.height - layout.height) * 0.5f);
            GLuint texture = 0;
            Vec4 color{};
            std::vector<Impl::UiVertex> vertices;
            std::vector<std::uint32_t> indices;
            const auto flush = [&]()
            {
                m_impl->drawUiGeometry(vertices, indices, color, texture, width, height);
                vertices.clear();
                indices.clear();
            };
            for (const auto& shaped : layout.glyphs)
            {
                const auto glyph = m_impl->glyphAtlas.getGlyph(shaped.face, shaped.glyphId, shaped.style.size);
                if (!glyph)
                {
                    flush();
                    drawSolid({originX + shaped.x, originY + shaped.y - shaped.style.size * 0.7f,
                               std::max(1.0f, shaped.advance * 0.7f), shaped.style.size * 0.7f},
                              {0.65f, 0.18f, 0.18f, command.color.w});
                    continue;
                }
                if (glyph->width <= 0 || glyph->height <= 0 || glyph->page >= m_impl->fontTextures.size())
                    continue;
                const auto& page = m_impl->glyphAtlas.getPages()[glyph->page];
                const auto nextTexture = m_impl->fontTextures[glyph->page];
                const Vec4 base = command.type == UIWidgetType::Label
                                      ? command.color
                                      : Vec4{command.textColor.x, command.textColor.y, command.textColor.z,
                                             command.textColor.w * command.color.w};
                const Vec4 nextColor{base.x * shaped.style.color.x, base.y * shaped.style.color.y,
                                     base.z * shaped.style.color.z, base.w * shaped.style.color.w};
                if (nextTexture != texture || nextColor.x != color.x || nextColor.y != color.y ||
                    nextColor.z != color.z || nextColor.w != color.w)
                {
                    flush();
                    texture = nextTexture;
                    color = nextColor;
                }
                appendQuad(vertices, indices,
                           {originX + shaped.x + glyph->bearingX, originY + shaped.y - glyph->bearingY,
                            static_cast<float>(glyph->width), static_cast<float>(glyph->height)},
                           static_cast<float>(glyph->x) / page.width, static_cast<float>(glyph->y) / page.height,
                           static_cast<float>(glyph->x + glyph->width) / page.width,
                           static_cast<float>(glyph->y + glyph->height) / page.height);
            }
            flush();
        }
        for (const auto& rect : command.compositionRects)
            drawSolid(rect, {0.8f, 0.85f, 1.0f, 1.0f});
        drawSolid(command.caretRect, {1.0f, 1.0f, 1.0f, 1.0f});
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
}
void SdlGlRenderDevice::present()
{
    if (m_impl && m_impl->window && m_impl->context)
    {
        SDL_GL_SwapWindow(m_impl->window);
        // All scene and editor draw lists have consumed their texture IDs at this point.
        m_impl->trimCaches(m_impl->trimPending);
    }
}

std::uint64_t SdlGlRenderDevice::getSubmittedDrawCount() const
{
    return m_impl ? m_impl->submittedDraws : 0;
}

std::size_t SdlGlRenderDevice::getResidentGpuBytes() const
{
    return m_impl ? m_impl->getResidentBytes() + m_impl->glyphAtlas.getStats().byteSize : 0;
}

GpuMemoryStats SdlGlRenderDevice::getGpuMemoryStats() const
{
    if (!m_impl)
        return {};
    const auto& gl = *m_impl;
    GpuMemoryStats stats{gl.getResidentBytes(), gl.glyphAtlas.getStats().byteSize};
    auto& bytes = stats.renderTargetBytes;
    // D24 按常见的四字节对齐存储估算。仅在独立分配时计入 GTAO 临时纹理。
    for (const auto id : gl.shadowDepths)
        if (id)
            bytes += std::size_t(gl.shadowResolution) * gl.shadowResolution * 4;
    if (!gl.sceneFramebuffer)
        return stats;
    const auto pixels = std::size_t(gl.sceneWidth) * gl.sceneHeight;
    bytes += pixels * (8 + 8 + 4 + 4 + 4 + 4); // HDR、环境光、深度、速度、两个 LDR 输出
    bytes += pixels * (8 * gl.taaTextures.size() + 4 * gl.taaDepthTextures.size());
    if (gl.deferred.geometry)
        bytes += pixels * (3 * 8 + 4);
    auto w = std::max(1, gl.sceneWidth / 2), h = std::max(1, gl.sceneHeight / 2);
    bytes += std::size_t(w) * h * (2 + (gl.gtaoRawTexture ? 8 : 0));
    for (const auto id : gl.bloomTextures)
    {
        if (id)
            bytes += std::size_t(w) * h * 8;
        w = std::max(1, w / 2);
        h = std::max(1, h / 2);
    }
    w = gl.sceneWidth;
    h = gl.sceneHeight;
    for (const auto id : gl.hzbTextures)
    {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
        if (id)
            bytes += std::size_t(w) * h * 4;
    }
    return stats;
}

GlyphAtlasStats SdlGlRenderDevice::getGlyphAtlasStats() const
{
    return m_impl ? m_impl->glyphAtlas.getStats() : GlyphAtlasStats{};
}

void SdlGlRenderDevice::setTextInputRect(const UIRect& rect)
{
    if (m_impl)
        m_impl->platform.setTextInputRect(rect, getViewportSize());
}

void SdlGlRenderDevice::setGpuMemoryBudget(const std::size_t bytes)
{
    if (m_impl)
        m_impl->gpuMemoryBudget = std::max<std::size_t>(bytes, 1024 * 1024);
}

// 窗口帧在交换缓冲后回收，离屏帧在下一帧首次提交前回收。
void SdlGlRenderDevice::trimGpuResources()
{
    if (m_impl && m_impl->context)
        m_impl->trimPending = true;
}
void* SdlGlRenderDevice::getNativeWindow() const
{
    return m_impl ? m_impl->window : nullptr;
}
void* SdlGlRenderDevice::getGlContext() const
{
    return m_impl ? m_impl->context : nullptr;
}
void SdlGlRenderDevice::setEventCallback(std::function<void(const void*)> callback)
{
    m_impl->platform.eventCallback = std::move(callback);
}

void SdlGlRenderDevice::setTextInputEnabled(const bool enabled)
{
    m_impl->platform.setTextInputEnabled(enabled);
}

void SdlGlRenderDevice::setCloseRequestCallback(std::function<void()> callback)
{
    m_impl->platform.closeRequestCallback = std::move(callback);
}
bool SdlGlRenderDevice::enableSceneRenderTarget(const bool enabled, const int width, const int height)
{
    if (!m_impl || !m_impl->context)
        return false;
    m_impl->sceneTargetEnabled = enabled;
    m_impl->presentSceneToWindow = !enabled;
    if (!enabled)
    {
        m_impl->destroySceneTarget();
        return true;
    }
    return m_impl->createSceneTarget(width, height);
}
bool SdlGlRenderDevice::resizeSceneRenderTarget(const int width, const int height)
{
    if (!m_impl || !m_impl->sceneTargetEnabled)
        return false;
    if (m_impl->sceneWidth == width && m_impl->sceneHeight == height)
        return true;
    return m_impl->createSceneTarget(width, height);
}
std::uintptr_t SdlGlRenderDevice::getSceneColorTexture() const
{
    if (!m_impl)
        return 0;
    return static_cast<std::uintptr_t>(m_impl->retroEnabled && m_impl->retroTexture ? m_impl->retroTexture
                                                                                    : m_impl->sceneColor);
}
std::uintptr_t SdlGlRenderDevice::getUiTexture(const std::string& path)
{
    return m_impl ? static_cast<std::uintptr_t>(m_impl->getOrCreateUiTexture(path)) : 0;
}
int SdlGlRenderDevice::getSceneTargetWidth() const
{
    return m_impl ? m_impl->sceneWidth : 0;
}
int SdlGlRenderDevice::getSceneTargetHeight() const
{
    return m_impl ? m_impl->sceneHeight : 0;
}
bool SdlGlRenderDevice::reloadShaders()
{
    return m_impl && m_impl->reloadRenderShaders();
}
bool SdlGlRenderDevice::validateShader(const std::string& path)
{
    if (!m_impl)
        return false;
    const auto source = ShaderPipeline::preprocess(path);
    if (!source.success)
    {
        m_impl->lastShaderError = source.error;
        return false;
    }
    std::string extension = std::filesystem::path(path).extension().string();
    const GLenum type = extension == ".vert" ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER;
    const GLuint shader = m_impl->compile(type, source.source.c_str());
    if (!shader)
        return false;
    m_impl->DeleteShader(shader);
    m_impl->lastShaderError.clear();
    return true;
}
bool SdlGlRenderDevice::validateMaterial(const CompiledMaterial& material, std::vector<MaterialDiagnostic>& diagnostics)
{
    if (!m_impl || !m_impl->materialPrograms)
        return false;
    const auto before = m_impl->materialPrograms->GetDiagnostics().size();
    bool valid = true;
    for (const auto pass : {MaterialPass::Base, MaterialPass::Shadow, MaterialPass::GBuffer})
        for (const auto geometry : {MaterialGeometry::Static, MaterialGeometry::Skinned, MaterialGeometry::Instanced})
            valid = m_impl->materialPrograms->getOrCreate(material, pass, geometry) != nullptr && valid;
    const auto& all = m_impl->materialPrograms->GetDiagnostics();
    diagnostics.insert(diagnostics.end(), all.begin() + before, all.end());
    if (!valid && diagnostics.empty())
        diagnostics.push_back(
            {MaterialDiagnosticSeverity::Error, {}, 0, -1, "Material GPU validation failed (cached failure)"});
    return valid;
}
void SdlGlRenderDevice::setExposure(const float exposure)
{
    if (m_impl)
        m_impl->exposure = std::clamp(exposure, 0.05f, 16.0f);
}
float SdlGlRenderDevice::getExposure() const
{
    return m_impl ? m_impl->exposure : 1.0f;
}
const std::string& SdlGlRenderDevice::GetLastShaderError() const
{
    static const std::string empty;
    return m_impl ? m_impl->lastShaderError : empty;
}
void SdlGlRenderDevice::setFxaaEnabled(const bool enabled)
{
    if (m_impl)
        m_impl->fxaaEnabled = enabled;
}
bool SdlGlRenderDevice::isFxaaEnabled() const
{
    return m_impl && m_impl->fxaaEnabled;
}
void SdlGlRenderDevice::setBloomEnabled(const bool enabled)
{
    if (m_impl)
        m_impl->bloomEnabled = enabled;
}
bool SdlGlRenderDevice::isBloomEnabled() const
{
    return m_impl && m_impl->bloomEnabled;
}
void SdlGlRenderDevice::setSsaoEnabled(const bool enabled)
{
    if (m_impl)
        m_impl->gtaoEnabled = enabled;
}
bool SdlGlRenderDevice::isSsaoEnabled() const
{
    return m_impl && m_impl->gtaoEnabled;
}
void SdlGlRenderDevice::setGtaoEnabled(const bool enabled)
{
    setSsaoEnabled(enabled);
}
bool SdlGlRenderDevice::isGtaoEnabled() const
{
    return isSsaoEnabled();
}
void SdlGlRenderDevice::setTaaEnabled(const bool enabled)
{
    if (m_impl)
    {
        m_impl->taaEnabled = enabled;
        if (!enabled)
            m_impl->historyValid = false;
    }
}
bool SdlGlRenderDevice::isTaaEnabled() const
{
    return m_impl && m_impl->taaEnabled;
}
float SdlGlRenderDevice::getLastGpuFrameMilliseconds() const
{
    return m_impl ? m_impl->lastGpuFrameMilliseconds : 0.0f;
}
std::size_t SdlGlRenderDevice::getHzbLevelCount() const
{
    return m_impl ? m_impl->hzbTextures.size() : 0;
}
bool SdlGlRenderDevice::isIndirectDrawSupported() const
{
    return m_impl && m_impl->indirectDrawSupported;
}
bool SdlGlRenderDevice::isGpuDrivenCullingSupported() const
{
    return m_impl && m_impl->computeCullingSupported;
}

bool SdlGlRenderDevice::rumbleController(const float lowFrequency, const float highFrequency,
                                         const std::uint32_t durationMilliseconds)
{
    return m_impl->platform.rumbleController(lowFrequency, highFrequency, durationMilliseconds);
}

bool SdlGlRenderDevice::isControllerConnected() const
{
    return m_impl->platform.isControllerConnected();
}

#ifdef TINYENGINE_TEST_HOOKS
std::vector<Vec4> SdlGlRenderDevice::ReadHdrAttachmentForTests(std::size_t attachment) const
{
    if (!m_impl || !m_impl->sceneFramebuffer || attachment > 2)
        return {};
    GLint previousFramebuffer = 0, previousReadBuffer = 0;
    glGetIntegerv(0x8CA6, &previousFramebuffer);
    glGetIntegerv(GL_READ_BUFFER, &previousReadBuffer);
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->sceneFramebuffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(attachment));
    std::vector<Vec4> pixels(static_cast<std::size_t>(m_impl->sceneWidth) * m_impl->sceneHeight);
    glReadPixels(0, 0, m_impl->sceneWidth, m_impl->sceneHeight, GL_RGBA, GL_FLOAT, pixels.data());
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
    glReadBuffer(static_cast<GLenum>(previousReadBuffer));
    return pixels;
}
std::size_t SdlGlRenderDevice::getMaterialProgramCompileCountForTests(MaterialPass pass) const
{
    return m_impl && m_impl->materialPrograms ? m_impl->materialPrograms->getCompileCount(pass) : 0;
}
#endif
} // namespace tinyengine

#ifdef TINYENGINE_TEST_HOOKS
namespace tinyengine
{
const std::vector<MaterialDiagnostic>& SdlGlRenderDevice::GetMaterialDiagnosticsForTests() const
{
    return m_impl->materialPrograms->GetDiagnostics();
}
} // namespace tinyengine
#endif
#ifdef TINYENGINE_TEST_HOOKS
namespace tinyengine
{
float SdlGlRenderDevice::readShadowDepthForTests(int x, int y, std::size_t cascade) const
{
    GLint old = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old);
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, m_impl->shadowFramebuffers[std::min<std::size_t>(cascade, 2)]);
    float depth = 1;
    glReadPixels(x, y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    m_impl->BindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old));
    return depth;
}
} // namespace tinyengine
#endif
