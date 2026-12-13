// 独立渲染验收探针：覆盖渲染图别名、遮挡历史、阴影合批、统计口径与 GL 缓存回收。
// 这些用例不修改任何生产代码，失败即代表当前实现存在可复现的回归或边界缺陷。
#include "tinyengine/ecs/components.h"
#include "tinyengine/ecs/ecs.h"
#include "tinyengine/platform/platform.h"
#include "tinyengine/render/material_compiler.h"
#include "tinyengine/render/render_graph.h"
#include "tinyengine/render/renderer.h"
#include "tinyengine/render/sdl_gl_render_device.h"
#ifdef TINYENGINE_HAS_VULKAN
#include "tinyengine/render/sdl_vulkan_render_device.h"
#endif
#include "tinyengine/resource/resource_manager.h"
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_opengl.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

using namespace tinyengine;
namespace
{
int failures = 0;
void check(const bool condition, const std::string& name)
{
    std::cout << (condition ? "PASS: " : "FAIL: ") << name << '\n';
    failures += !condition;
}

RenderGraphResourceDesc desc(const char* name, const std::uint32_t format = 2)
{
    return {RenderGraphResourceType::Texture, name, 64, 64, 1, format};
}

bool testGraphEdges()
{
    // 导入的 Dep1 类似上一帧 HZB。必须在 P1 覆盖它之前由 P0 读完旧值。
    RenderGraph reversed;
    const auto dep1 = reversed.importResource(desc("Dep1", 1));
    const auto dep2 = reversed.importResource(desc("Dep2", 1));
    const auto ra = reversed.createResource(desc("RA"));
    const auto rb = reversed.createResource(desc("RB"));
    reversed.addPass({"P0", {dep1}, {ra, dep2}, {}});
    reversed.addPass({"P1", {}, {rb, dep1}, {}});
    reversed.addPass({"P2", {rb, dep2}, {}, {}});
    std::string error;
    const bool compiled = reversed.compile(&error);
    check(compiled && error.empty(), "reverse-order graph compiles");
    if (!compiled)
        return false;
    check(reversed.GetExecutionOrder() == std::vector<std::size_t>{0, 1, 2},
          "imported history is read before its first overwrite");
    const auto* raLife = reversed.getLifetime(ra);
    const auto* rbLife = reversed.getLifetime(rb);
    check(raLife && rbLife && raLife->aliasSlot == rbLife->aliasSlot,
          "non-overlapping lifetimes reuse one physical slot");
    RenderGraph futureRead;
    const auto later = futureRead.createResource(desc("Later"));
    const auto middle = futureRead.createResource(desc("Middle"));
    const auto spanning = futureRead.createResource(desc("Spanning"));
    std::vector<int> order;
    futureRead.addPass({"Consumer", {later}, {middle}, [&] { order.push_back(0); }});
    futureRead.addPass({"Producer", {}, {later, spanning}, [&] { order.push_back(1); }});
    futureRead.addPass({"Last", {spanning}, {}, [&] { order.push_back(2); }});
    const bool scheduled = futureRead.compile(&error);
    check(scheduled && futureRead.execute(&error) && order == std::vector<int>{1, 0, 2},
          "a transient producer executes before its earlier-declared consumer");
    if (scheduled)
    {
        const auto* span = futureRead.getLifetime(spanning);
        const auto* mid = futureRead.getLifetime(middle);
        check(span && mid && span->firstPass == 0 && span->lastPass == 2 && mid->firstPass == 1 &&
                  mid->lastPass == 1 && span->aliasSlot != mid->aliasSlot,
              "scheduled intervals prevent unsafe reuse across reordered passes");
    }
    RenderGraph cycle;
    const auto x = cycle.createResource(desc("X"));
    const auto y = cycle.createResource(desc("Y"));
    cycle.addPass({"Make X", {y}, {x}, {}});
    cycle.addPass({"Make Y", {x}, {y}, {}});
    check(!cycle.compile(&error) && error.find("cycle") != std::string::npos && !cycle.execute(),
          "cyclic producers are diagnosed and cannot execute");
    RenderGraph versions;
    const auto v = versions.createResource(desc("Versioned"));
    versions.addPass({"Consume first", {v}, {}, {}});
    versions.addPass({"Initialize", {}, {v}, {}});
    versions.addPass({"Update", {v}, {v}, {}});
    versions.addPass({"Consume update", {v}, {}, {}});
    check(versions.compile(&error) && versions.GetExecutionOrder() == std::vector<std::size_t>{1, 0, 2, 3},
          "early consumer reads the initial version before a read-modify-write pass");
    RenderGraph uninitialized;
    const auto missing = uninitialized.createResource(desc("Missing"));
    uninitialized.addPass({"Self read", {missing}, {missing}, {}});
    check(!uninitialized.compile(&error) && error.find("before it is written") != std::string::npos,
          "a pass cannot initialize its own transient input");

    RenderGraph overlap;
    const auto a = overlap.createResource(desc("A"));
    const auto b = overlap.createResource(desc("B"));
    overlap.addPass({"Write A", {}, {a}, {}});
    overlap.addPass({"Write B", {}, {b}, {}});
    overlap.addPass({"Read A", {a}, {}, {}});
    overlap.addPass({"Read B", {b}, {}, {}});
    check(overlap.compile(&error), "overlapping-lifetime graph compiles");
    check(overlap.getLifetime(a)->aliasSlot != overlap.getLifetime(b)->aliasSlot,
          "overlapping lifetimes keep distinct physical slots");

    RenderGraph imported;
    const auto i0 = imported.importResource(desc("I0"));
    const auto i1 = imported.importResource(desc("I1"));
    imported.addPass({"Import user", {i0, i1}, {}, {}});
    check(imported.compile(&error) && imported.getLifetime(i0)->aliasSlot != imported.getLifetime(i1)->aliasSlot,
          "imported resources never share a physical slot");

    RenderGraph invalid;
    invalid.addPass({"Bad read", {{99}}, {}, {}});
    check(!invalid.compile(&error) && error.find("invalid resource") != std::string::npos,
          "invalid graph read is rejected with a diagnostic");

    RenderGraph throwing;
    const auto scratch = throwing.createResource(desc("Scratch"));
    throwing.addPass({"Failure", {}, {scratch}, [] { throw std::runtime_error("boom"); }});
    check(throwing.compile(&error) && !throwing.execute(&error) && error.find("Failure") != std::string::npos &&
              error.find("boom") != std::string::npos,
          "pass exception becomes a named graph error");
    std::vector<float> timings;
    check(throwing.execute(nullptr, &timings) == false && timings.size() == 1,
          "timing buffer matches pass count even after a failing pass");
    throwing.releaseCallbacks();
    check(!throwing.execute(&error) && error.find("compiled") != std::string::npos,
          "released graph refuses frame replay");

    RenderGraph timed;
    const auto t0 = timed.createResource(desc("T0"));
    timed.addPass({"Timed", {}, {t0}, [] {}});
    check(timed.compile(&error) && timed.execute(nullptr, &timings) && timings.size() == 1 && timings[0] >= 0.0f,
          "pass CPU timing is reported per pass");
    return true;
}

struct AuditDevice : RenderDevice
{
    InputState input;
    Vec2 viewport{1280, 720};
    std::size_t currentCascade = 0;
    std::array<std::vector<RenderItem>, 3> cascadeShadows;
    std::vector<RenderItem> scene;
    std::vector<std::size_t> shadowBatchSizes;
    std::uint64_t draws = 0;
    bool initialize() override { return true; }
    void shutdown() override {}
    bool pumpEvents() override { return true; }
    const InputState& GetInputState() const override { return input; }
    float getAspectRatio() const override { return viewport.x / viewport.y; }
    Vec2 getViewportSize() const override { return viewport; }
    void beginShadowPass(const FrameView&, std::size_t cascade) override { currentCascade = cascade; }
    void drawShadow(const RenderItem& item) override
    {
        cascadeShadows[currentCascade].push_back(item);
        shadowBatchSizes.push_back(1);
        ++draws;
    }
    void drawShadowInstanced(const std::vector<RenderItem>& items) override
    {
        cascadeShadows[currentCascade].insert(cascadeShadows[currentCascade].end(), items.begin(), items.end());
        shadowBatchSizes.push_back(items.size());
        ++draws;
    }
    void endShadowPass() override {}
    void beginFrame(const FrameView&) override { scene.clear(); }
    void drawSkybox() override {}
    void draw(const RenderItem& item) override
    {
        scene.push_back(item);
        ++draws;
    }
    void drawInstanced(const std::vector<RenderItem>& items) override
    {
        scene.insert(scene.end(), items.begin(), items.end());
        ++draws;
    }
    void drawParticles(const std::vector<Particle>&) override {}
    void drawGpuParticles(const std::vector<GpuParticleEmitter>&) override {}
    void executePostProcess(PostProcessPass) override {}
    void endFrame() override {}
    void drawUi(const std::vector<UIDrawCommand>&) override {}
    void present() override {}
    std::uint64_t getSubmittedDrawCount() const override { return draws; }
    std::size_t getResidentGpuBytes() const override { return 0; }
    void setGpuMemoryBudget(std::size_t) override {}
    void trimGpuResources() override {}
};

void resetCascades(AuditDevice& device)
{
    for (auto& cascade : device.cascadeShadows)
        cascade.clear();
    device.shadowBatchSizes.clear();
}

void testOcclusionAndBatches(const std::filesystem::path& root, ResourceManager& resources)
{
    const std::string mesh = (root / "audit.mesh").generic_string();
    const std::string material = (root / "audit.mat").generic_string();
    PlatformFile::writeAllText(mesh, "v -0.5 -0.5 0\nv 0.5 -0.5 0\nv 0.5 0.5 0\nv -0.5 0.5 0\nf 1 2 3\nf 1 3 4\n");
    PlatformFile::writeAllText(material, "TINY_MAT 3 instance\nparent \"builtin:PBR\"\nparameter \"BaseColor\" Vec4 1 "
                                         "0 0 1\nparameter \"Emissive\" Vec3 4 0 0\n");

    Renderer renderer;
    renderer.setResourceManager(&resources);
    auto device = std::make_unique<AuditDevice>();
    auto* audit = device.get();
    check(renderer.initialize(std::move(device)), "audit capture device initializes");
    renderer.setCameraOverride(true, {}, {});
    renderer.setRenderPath(RenderPath::Deferred);
    World world;
    const auto wall = world.createEntity("Wall");
    world.AddComponent(wall, MeshComponent{mesh, material});
    auto* wallTransform = world.GetComponent<TransformComponent>(wall);
    wallTransform->position = {0, 0, -3};
    wallTransform->scale = {8, 3, 1};
    std::vector<Entity> instances;
    for (float x : {-1.4f, -0.7f, 0.0f, 0.7f, 1.4f})
    {
        const auto entity = world.createEntity("Instance");
        world.AddComponent(entity, MeshComponent{mesh, material});
        world.GetComponent<TransformComponent>(entity)->position = {x, 0, -5};
        instances.push_back(entity);
    }
    renderer.renderFrame(world);
    renderer.renderFrame(world);
    check(renderer.GetFrameView().occlusionHistoryValid, "static scene restores occlusion history after two frames");
    wallTransform->position.x += 0.2f;
    renderer.renderFrame(world);
    check(!renderer.GetFrameView().occlusionHistoryValid, "moving an occluder invalidates occlusion history");
    renderer.renderFrame(world);
    check(renderer.GetFrameView().occlusionHistoryValid, "occlusion history recovers after the occluder settles");
    world.destroyEntity(wall);
    renderer.renderFrame(world);
    check(!renderer.GetFrameView().occlusionHistoryValid, "deleting an occluder invalidates occlusion history");
    renderer.renderFrame(world);
    check(renderer.GetFrameView().occlusionHistoryValid, "occlusion history recovers after deletion");
    const auto replacement = world.createEntity("Replacement");
    world.AddComponent(replacement, MeshComponent{mesh, material});
    world.GetComponent<TransformComponent>(replacement)->position = {0, 0, -3};
    world.GetComponent<TransformComponent>(replacement)->scale = {8, 3, 1};
    renderer.renderFrame(world);
    check(!renderer.GetFrameView().occlusionHistoryValid, "equal-count occluder replacement invalidates history");
    renderer.renderFrame(world);
    renderer.setCameraOverride(true, {0, 0, 0}, {0, 40, 0});
    renderer.renderFrame(world);
    check(renderer.GetFrameView().resetTemporalHistory && !renderer.GetFrameView().occlusionHistoryValid,
          "camera jump resets temporal and occlusion history");
    renderer.setCameraOverride(true, {}, {});
    renderer.renderFrame(world);
    const bool wasValid = renderer.GetFrameView().occlusionHistoryValid;
    audit->viewport = {640, 360};
    renderer.renderFrame(world);
    check(renderer.GetFrameView().resetTemporalHistory && !renderer.GetFrameView().occlusionHistoryValid,
          "viewport resize resets temporal history (previous=" + std::to_string(wasValid) + ")");
    audit->viewport = {1280, 720};

    resetCascades(*audit);
    renderer.renderFrame(world);
    const auto& view = renderer.GetFrameView();
    const auto& profile = renderer.GetLastFrameProfile();
    bool cascadeCountsMatch = true;
    bool expectedCastersPresent = true;
    for (std::size_t cascade = 0; cascade < view.kMaxShadowCascades; ++cascade)
    {
        cascadeCountsMatch &= profile.shadowCasters[cascade] == audit->cascadeShadows[cascade].size();
        for (const auto& item : audit->scene)
        {
            if (!(item.shadowCascadeMask & (1u << cascade)))
                continue;
            expectedCastersPresent &= std::any_of(audit->cascadeShadows[cascade].begin(),
                                                  audit->cascadeShadows[cascade].end(),
                                                  [&](const RenderItem& shadow) { return shadow.entity == item.entity; });
        }
    }
    check(cascadeCountsMatch, "per-cascade caster counters match submitted draw items");
    check(expectedCastersPresent, "every scene caster appears in each cascade its mask declares");
    check(std::any_of(audit->shadowBatchSizes.begin(), audit->shadowBatchSizes.end(),
                      [](std::size_t size) { return size > 1; }),
          "identical static casters are submitted as an instanced batch");
    check(profile.sceneBatches >= 1 && profile.sceneBatches < instances.size() + 1,
          "identical scene materials share batches");
    check(profile.passMilliseconds.size() == profile.graphPasses, "profile reports one timing per graph pass");
    const float passSum = std::accumulate(profile.passMilliseconds.begin(), profile.passMilliseconds.end(), 0.0f);
    check(std::abs(passSum - (profile.shadowMilliseconds + profile.sceneMilliseconds + profile.postMilliseconds)) <
              0.001f,
          "pass timings add up to the shadow/scene/post groups");
    check(profile.totalMilliseconds + 0.001f >= passSum, "total frame time covers all pass timings");
    check(profile.submittedDraws > 0 && renderer.getLastDrawCallCount() >= profile.sceneBatches,
          "backend draw counter is populated independently from Null-device estimate");
    std::string replayError;
    check(!renderer.GetLastRenderGraph().execute(&replayError) && !replayError.empty(),
          "last frame graph cannot be replayed after presentation");
    std::uint32_t rawSlot = 0, bloomSlot = 0, filteredSlot = 0;
    for (std::uint32_t id = 1;; ++id)
    {
        const auto* resource = renderer.GetLastRenderGraph().getResource({id});
        if (!resource)
            break;
        if (resource->name == "GTAORaw")
            rawSlot = renderer.GetLastRenderGraph().getLifetime({id})->aliasSlot;
        else if (resource->name == "BloomLevel0")
            bloomSlot = renderer.GetLastRenderGraph().getLifetime({id})->aliasSlot;
        else if (resource->name == "GTAO")
            filteredSlot = renderer.GetLastRenderGraph().getLifetime({id})->aliasSlot;
    }
    check(rawSlot != 0 && rawSlot == bloomSlot && filteredSlot != 0 && filteredSlot != rawSlot,
          "GTAO raw and BloomLevel0 share one slot while filtered GTAO stays separate");
    renderer.shutdown();
}

void testContentVersions(const std::filesystem::path& root, ResourceManager& resources)
{
    const std::string path = (root / "versioned.mesh").generic_string();
    PlatformFile::writeAllText(path, "v -0.5 -0.5 0\nv 0.5 -0.5 0\nv 0.5 0.5 0\nf 1 2 3\n");
    auto mesh = resources.load<MeshResource>(path);
    check(mesh && mesh->isReady() && mesh->getContentVersion() > 0, "successful load publishes a content version");
    const auto first = mesh->getContentVersion();
    check(mesh->load(path) && mesh->getContentVersion() > first, "in-place reload publishes a new version");
    const auto second = mesh->getContentVersion();
    check(resources.reload(path) && mesh->getContentVersion() > second, "manager reload publishes a new version");
}

void testGlOcclusionRecovery(const std::filesystem::path& root, ResourceManager& resources)
{
    const std::string green = (root / "audit-green.mat").generic_string();
    PlatformFile::writeAllText(green, "TINY_MAT 3 instance\nparent \"builtin:PBR\"\nparameter \"BaseColor\" Vec4 0 "
                                      "1 0 1\nparameter \"Emissive\" Vec3 0 4 0\n");
    Renderer renderer;
    renderer.setResourceManager(&resources);
    auto device = std::make_unique<SdlGlRenderDevice>(256, 144, "Render Audit Occlusion");
    auto* gl = device.get();
    if (!renderer.initialize(std::move(device)))
    {
        std::cerr << "OpenGL context unavailable; occlusion recovery probe skipped.\n";
        return;
    }
    SDL_HideWindow(static_cast<SDL_Window*>(gl->getNativeWindow()));
    const GLenum initError = glGetError();
    check(initError == GL_NO_ERROR, "single GL initialization succeeds (code=" + std::to_string(initError) + ")");
    gl->enableSceneRenderTarget(true, 256, 144);
    gl->setBloomEnabled(false);
    gl->setGtaoEnabled(false);
    gl->setTaaEnabled(false);
    gl->setFxaaEnabled(false);
    renderer.setCameraOverride(true, {}, {});
    World world;
    const auto wall = world.createEntity("Wall");
    world.AddComponent(wall, MeshComponent{(root / "audit.mesh").generic_string(), green});
    auto* transform = world.GetComponent<TransformComponent>(wall);
    transform->position = {0, 0, -3};
    transform->scale = {8, 5, 1};
    for (float x : {-0.7f, 0.7f})
    {
        const auto instance = world.createEntity("Hidden");
        world.AddComponent(instance, MeshComponent{(root / "audit.mesh").generic_string(),
                                                    (root / "audit.mat").generic_string()});
        world.GetComponent<TransformComponent>(instance)->position = {x, -1.1518f, -5};
        world.GetComponent<TransformComponent>(instance)->scale = {0.5f, 1.276f, 1};
    }
    std::vector<unsigned char> pixels(256 * 144 * 4);
    const auto countRed = [&]()
    {
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(gl->getSceneColorTexture()));
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        int count = 0;
        for (std::size_t i = 0; i < pixels.size(); i += 4)
            count += pixels[i] > 180 && pixels[i + 1] < 80 && pixels[i + 2] < 80;
        return count;
    };
    renderer.renderFrame(world);
    renderer.renderFrame(world);
    const int hidden = countRed();
    world.destroyEntity(wall);
    renderer.renderFrame(world);
    const int revealed = countRed();
    check(hidden < 40 && revealed > 100 && revealed > hidden + 60,
          "occluded instances reappear on the first frame after wall removal (" + std::to_string(hidden) + " -> " +
              std::to_string(revealed) + ")");
    check(renderer.GetFrameView().occlusionHistoryValid == false,
          "occluder removal invalidates GPU culling history before the recovery frame");
    renderer.renderFrame(world);
    check(renderer.GetFrameView().occlusionHistoryValid, "GPU culling history recovers on the following static frame");
    const GLenum glError = glGetError();
    check(glError == GL_NO_ERROR, "occlusion recovery produces no OpenGL error (code=" + std::to_string(glError) + ")");
    renderer.shutdown();
}

std::string makePpm(const std::filesystem::path& path, const int size, const int channel)
{
    std::string data = "P3\n" + std::to_string(size) + ' ' + std::to_string(size) + "\n255\n";
    for (int i = 0; i < size * size; ++i)
        data += std::to_string(channel) + " 0 0 ";
    PlatformFile::writeAllText(path.generic_string(), data);
    return path.generic_string();
}

void testGlCachePolicy(const std::filesystem::path& root)
{
    SdlGlRenderDevice device(64, 64, "Render Audit GL");
    if (!device.initialize())
    {
        std::cerr << "OpenGL context unavailable; GL cache policy probe skipped.\n";
        return;
    }
    SDL_HideWindow(static_cast<SDL_Window*>(device.getNativeWindow()));
    device.setFxaaEnabled(false);
    device.setBloomEnabled(false);
    device.setGtaoEnabled(false);
    device.setTaaEnabled(false);

    // 24 个独立资源对象，各自有唯一内容版本，模拟反复原地热重载产生的旧纹理。
    const auto texturePath = makePpm(root / "cache-source.ppm", 8, 128);
    std::vector<GLuint> handles;
    std::vector<std::shared_ptr<TextureResource>> owners;
    RenderItem item;
    auto mesh = std::make_shared<MeshResource>();
    check(mesh->load((root / "audit.mesh").generic_string()), "cache probe mesh loads");
    item.mesh = mesh;
    for (int i = 0; i < 24; ++i)
    {
        auto texture = std::make_shared<TextureResource>();
        check(texture->load(texturePath), "cache probe texture loads");
        item.texture = texture;
        device.beginFrame(FrameView{});
        device.draw(item);
        GLint bound = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        handles.push_back(static_cast<GLuint>(bound));
        device.endFrame();
        owners.push_back(std::move(texture));
    }
    item.texture.reset();
    const auto beforeRelease = device.getResidentGpuBytes();
    owners.clear();
    for (int i = 0; i < 4; ++i)
    {
        device.beginFrame(FrameView{});
        device.endFrame();
    }
    const auto aliveWithoutPresent = std::count_if(handles.begin(), handles.end(), [](GLuint id)
                                                   { return glIsTexture(id) == GL_TRUE; });
    check(aliveWithoutPresent == 0 && device.getResidentGpuBytes() < beforeRelease,
          "offscreen frames retire expired texture versions without present (remaining=" +
              std::to_string(aliveWithoutPresent) + ")");
    const auto memory = device.getGpuMemoryStats();
    check(memory.cacheBytes > 0 && memory.cacheBytes + memory.glyphAtlasBytes == device.getResidentGpuBytes() &&
              memory.renderTargetBytes > 0, "GL reports targets separately from the budgeted cache and glyph atlas");
    device.present();
    const auto aliveAfterPresent = std::count_if(handles.begin(), handles.end(), [](GLuint id)
                                                 { return glIsTexture(id) == GL_TRUE; });
    check(aliveAfterPresent <= 1, "expired texture versions retire after present (remaining=" +
                                      std::to_string(aliveAfterPresent) + ")");

    // 预算型淘汰：8 张 256x256 纹理超过 1 MiB，按确定访问序列应淘汰最久未用的 4 张。
    const auto largePath = makePpm(root / "cache-large.ppm", 256, 64);
    std::vector<std::shared_ptr<TextureResource>> hotOwners;
    std::vector<GLuint> hotHandles;
    device.setGpuMemoryBudget(1200ull * 1024ull);
    int evictedOld = 0, keptRecent = 0;
    // GL 可以立即复用已释放的纹理编号。每次回收后、下一次分配前检查刚被淘汰的编号。
    const auto inspectBoundary = [&]
    {
        const auto n = hotHandles.size();
        if (n <= 4)
            return;
        evictedOld += !glIsTexture(hotHandles[n - 5]);
        check(std::all_of(hotHandles.end() - 4, hotHandles.end(), [](GLuint id) { return glIsTexture(id); }),
              "each budget boundary retains the four most recently accessed textures");
        check(device.getGpuMemoryStats().cacheBytes <= 1200ull * 1024ull,
              "cache fits the budget before allocating the next texture");
    };
    for (int i = 0; i < 8; ++i)
    {
        auto texture = std::make_shared<TextureResource>();
        check(texture->load(largePath), "LRU probe texture loads");
        item.texture = texture;
        device.beginFrame(FrameView{});
        inspectBoundary();
        device.draw(item);
        GLint bound = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        hotHandles.push_back(static_cast<GLuint>(bound));
        device.endFrame();
        hotOwners.push_back(std::move(texture));
    }
    device.present();
    inspectBoundary();
    for (int i = 4; i < 8; ++i)
        keptRecent += glIsTexture(hotHandles[i]) == GL_TRUE;
    std::cout << "GL texture names across frame boundaries:";
    for (const auto id : hotHandles)
        std::cout << ' ' << id;
    std::cout << '\n';
    check(evictedOld == 4 && keptRecent == 4,
          "budget eviction removes least-recently-used textures first (evicted=" + std::to_string(evictedOld) +
              ", kept=" + std::to_string(keptRecent) + ")");
    check(device.getResidentGpuBytes() <= 1200ull * 1024ull, "resident cache stays within the requested budget");
    device.beginFrame(FrameView{});
    device.draw(item);
    device.trimGpuResources();
    device.endFrame();
    check(device.getGpuMemoryStats().cacheBytes > 0, "explicit trim defers destruction until the frame boundary");
    device.beginFrame(FrameView{});
    check(device.getGpuMemoryStats().cacheBytes == 0, "offscreen frame boundary honors explicit trim");
    device.endFrame();
    check(glGetError() == GL_NO_ERROR, "cache trim produces no OpenGL error");
    device.shutdown();
}
#ifdef TINYENGINE_HAS_VULKAN
std::shared_ptr<MaterialRenderProxy> texturedAuditProxy()
{
    MaterialDefinitionData data;
    data.sourcePath = "audit:texture";
    data.graph.setFormatVersion(3);
    data.renderState.shadingModel = MaterialShadingModel::Unlit;
    data.graph.addNode(MaterialNodeType::SurfaceOutput, "Surface");
    MaterialParameterDecl color;
    color.name = "Color";
    color.type = MaterialParameterType::Vec4;
    color.defaultValue = Vec4{1, 0, 0, 1};
    data.parameters.push_back(color);
    const auto colorNode = data.graph.addNode(MaterialNodeType::VectorParameter, "Color");
    data.graph.GetNodes().back().parameterName = "Color";
    const auto colorMask = data.graph.addNode(MaterialNodeType::ComponentMask, "RGB");
    data.graph.GetNodes().back().channelMask = "xyz";
    data.graph.connect(colorNode, colorMask, 0);
    data.graph.connect(colorMask, 1, 0);
    data.parameters.clear();
    data.graph.GetNodes().resize(1);
    data.graph.GetLinks().clear();
    MaterialParameterDecl parameter;
    parameter.name = "Map";
    parameter.type = MaterialParameterType::Texture2D;
    parameter.defaultValue = std::string{};
    parameter.sampling = TextureSampling::Linear;
    data.parameters.push_back(parameter);
    const auto handle = data.graph.addNode(MaterialNodeType::TextureParameter, "Map");
    data.graph.GetNodes().back().parameterName = "Map";
    const auto sample = data.graph.addNode(MaterialNodeType::TextureSample, "Sample");
    data.graph.connect(handle, sample, 0);
    const auto mask = data.graph.addNode(MaterialNodeType::ComponentMask, "RGB");
    data.graph.GetNodes().back().channelMask = "xyz";
    data.graph.connect(sample, mask, 0);
    data.graph.connect(mask, 1, 0);
    auto compiled = MaterialCompiler{}.compile(data);
    if (!compiled.Success())
    {
        for (const auto& diagnostic : compiled.diagnostics)
            std::cerr << "Audit material diagnostic: " << diagnostic.message << '\n';
        return {};
    }
    auto proxy = std::make_shared<MaterialRenderProxy>();
    proxy->compiled = compiled.material;
    proxy->state = data.renderState;
    for (const auto& slot : proxy->compiled->layout.numericSlots)
    {
        const auto found = std::find_if(data.parameters.begin(), data.parameters.end(),
                                        [&](const auto& candidate) { return candidate.name == slot.name; });
        if (found != data.parameters.end())
            proxy->numericSlots.push_back(materialNumericSlot(found->defaultValue));
    }
    for (const auto& slot : proxy->compiled->layout.textureSlots)
        proxy->textures.push_back({slot.name, slot.slot, {}, slot.sampling});
    return proxy;
}

void testVulkanCachePolicy(const std::filesystem::path& root)
{
    SdlVulkanRenderDevice device(64, 64, "Render Audit Vulkan");
    if (!device.initialize())
    {
        std::cerr << "Vulkan context unavailable; Vulkan cache policy probe skipped.\n";
        return;
    }
    SDL_HideWindow(static_cast<SDL_Window*>(device.getNativeWindow()));
    device.enableSceneRenderTarget(true, 64, 64);
    device.setTaaEnabled(false);
    device.setFxaaEnabled(false);
    device.setBloomEnabled(false);
    device.setGtaoEnabled(false);
    RenderItem item;
    auto mesh = std::make_shared<MeshResource>();
    check(mesh->load((root / "audit.mesh").generic_string()), "Vulkan cache probe mesh loads");
    item.mesh = mesh;
    auto baseProxy = texturedAuditProxy();
    check(baseProxy && !baseProxy->textures.empty(), "Vulkan cache probe material compiles");
    if (!baseProxy || baseProxy->textures.empty())
    {
        device.shutdown();
        return;
    }
    const auto texturePath = makePpm(root / "vk-cache-source.ppm", 8, 96);
    std::vector<std::shared_ptr<TextureResource>> owners;
    for (int i = 0; i < 24; ++i)
    {
        auto proxy = std::make_shared<MaterialRenderProxy>(*baseProxy);
        auto texture = std::make_shared<TextureResource>();
        check(texture->load(texturePath), "Vulkan cache probe texture loads");
        proxy->textures[0].resource = texture;
        proxy->textures[0].version = 20000 + i;
        proxy->valueHash = 20000 + i;
        item.materialProxy = proxy;
        device.beginFrame(FrameView{});
        device.draw(item);
        device.endFrame();
        device.present();
        owners.push_back(std::move(texture));
    }
    const auto before = device.getResidentGpuBytes();
    const auto generation = device.getSceneGeneration();
    owners.clear();
    device.beginFrame(FrameView{});
    device.endFrame();
    device.present();
    const auto after = device.getResidentGpuBytes();
    const auto memory = device.getGpuMemoryStats();
    check(memory.cacheBytes > 0 && memory.cacheBytes + memory.glyphAtlasBytes == after && memory.renderTargetBytes > 0,
          "Vulkan reports targets separately from the budgeted cache and glyph atlas");
    check(after < before && device.getSceneGeneration() > generation,
          "Vulkan retires expired texture versions at the next frame boundary (" + std::to_string(before) + " -> " +
              std::to_string(after) + ")");
    const auto largePath = makePpm(root / "vk-cache-large.ppm", 256, 64);
    device.setGpuMemoryBudget(1200ull * 1024ull);
    owners.clear();
    for (int i = 0; i < 8; ++i)
    {
        auto proxy = std::make_shared<MaterialRenderProxy>(*baseProxy);
        auto texture = std::make_shared<TextureResource>();
        check(texture->load(largePath), "Vulkan LRU probe texture loads");
        proxy->textures[0].resource = texture;
        proxy->textures[0].version = 30000 + i;
        proxy->valueHash = 30000 + i;
        item.materialProxy = proxy;
        device.beginFrame(FrameView{});
        device.draw(item);
        device.endFrame();
        device.present();
        owners.push_back(std::move(texture));
    }
    device.beginFrame(FrameView{});
    device.endFrame();
    device.present();
    check(device.getResidentGpuBytes() <= 1200ull * 1024ull,
          "Vulkan resident cache stays within budget (" + std::to_string(device.getResidentGpuBytes()) + " bytes)");
    check(device.getValidationErrorCount() == 0, "Vulkan cache retirement produces no validation error");
    device.shutdown();
}
#endif
} // namespace

int main()
{
    const auto root = std::filesystem::absolute("saved/RenderAudit") /
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root);
    ResourceManager resources;
    resources.initialize(nullptr, root);

    testGraphEdges();
    testContentVersions(root, resources);
    testOcclusionAndBatches(root, resources);
    testGlOcclusionRecovery(root, resources);
    testGlCachePolicy(root);
#ifdef TINYENGINE_HAS_VULKAN
    testVulkanCachePolicy(root);
#endif

    resources.shutdown();
    std::cout << "Render audit failures: " << failures << '\n';
    return failures ? 1 : 0;
}
