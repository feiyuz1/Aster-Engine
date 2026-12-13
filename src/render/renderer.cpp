// 文件：src/render/renderer.cpp
// 作用：组织相机、可见性、光照、阴影、后处理和 UI 的逐帧渲染。
// 约定：GPU 对象只应在拥有图形上下文的线程创建、使用和销毁。
// 类型：实现文件。

#include "tinyengine/render/renderer.h"

#include "tinyengine/core/logger.h"
#include "tinyengine/ecs/components.h"
#include "tinyengine/ecs/ecs.h"
#include "tinyengine/platform/platform.h"
#include "tinyengine/resource/resource_manager.h"
#include "tinyengine/vfx/particle_system.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace tinyengine
{
bool NullRenderDevice::initialize()
{
    return true;
}
void NullRenderDevice::shutdown() {}
bool NullRenderDevice::pumpEvents()
{
    return true;
}
const InputState& NullRenderDevice::GetInputState() const
{
    return m_inputState;
}
float NullRenderDevice::getAspectRatio() const
{
    return 16.0f / 9.0f;
}
Vec2 NullRenderDevice::getViewportSize() const
{
    return {1280.0f, 720.0f};
}
void NullRenderDevice::beginShadowPass(const FrameView&, const std::size_t) {}
void NullRenderDevice::drawShadow(const RenderItem&) {}
void NullRenderDevice::drawShadowInstanced(const std::vector<RenderItem>&) {}
void NullRenderDevice::endShadowPass() {}
void NullRenderDevice::beginFrame(const FrameView&) {}
void NullRenderDevice::drawSkybox() {}
void NullRenderDevice::draw(const RenderItem&) {}
void NullRenderDevice::drawInstanced(const std::vector<RenderItem>&) {}
void NullRenderDevice::drawParticles(const std::vector<Particle>&) {}
void NullRenderDevice::drawGpuParticles(const std::vector<GpuParticleEmitter>&) {}
void NullRenderDevice::executePostProcess(const PostProcessPass) {}
void NullRenderDevice::endFrame() {}
void NullRenderDevice::drawUi(const std::vector<UIDrawCommand>&) {}
void NullRenderDevice::present() {}
std::size_t NullRenderDevice::getResidentGpuBytes() const
{
    return 0;
}
void NullRenderDevice::setGpuMemoryBudget(const std::size_t bytes)
{
    m_gpuBudget = bytes;
}
void NullRenderDevice::trimGpuResources() {}

void RenderQueue::addItem(RenderItem item)
{
    m_items.push_back(std::move(item));
}
void RenderQueue::sort()
{
    std::sort(m_items.begin(), m_items.end(),
              [](const RenderItem& lhs, const RenderItem& rhs)
              {
                  if (lhs.transparent != rhs.transparent)
                      return !lhs.transparent;
                  return lhs.transparent ? lhs.distanceToCamera > rhs.distanceToCamera
                                         : lhs.distanceToCamera < rhs.distanceToCamera;
              });
}
void RenderQueue::clear()
{
    m_items.clear();
}
const std::vector<RenderItem>& RenderQueue::GetItems() const
{
    return m_items;
}

namespace
{
// 用六个裁剪平面测试世界包围盒；只在整个盒子位于某个平面外时剔除。
bool intersectsFrustum(const Aabb& bounds, const Mat4& viewProjection)
{
    for (std::size_t axis = 0; axis < 3; ++axis)
        for (float sign : {-1.0f, 1.0f})
        {
            const Vec3 normal{viewProjection.at(3, 0) + sign * viewProjection.at(axis, 0),
                              viewProjection.at(3, 1) + sign * viewProjection.at(axis, 1),
                              viewProjection.at(3, 2) + sign * viewProjection.at(axis, 2)};
            const float offset = viewProjection.at(3, 3) + sign * viewProjection.at(axis, 3);
            const Vec3 support{normal.x >= 0 ? bounds.maximum.x : bounds.minimum.x,
                               normal.y >= 0 ? bounds.maximum.y : bounds.minimum.y,
                               normal.z >= 0 ? bounds.maximum.z : bounds.minimum.z};
            if (dot(normal, support) + offset < -0.00001f)
                return false;
        }
    return true;
}

float matrixDifference(const Mat4& left, const Mat4& right)
{
    float difference = 0;
    for (std::size_t index = 0; index < left.data.size(); ++index)
        difference = std::max(difference, std::abs(left.data[index] - right.data[index]));
    return difference;
}

Aabb transformBounds(const Aabb& bounds, const Mat4& matrix)
{
    const Vec3 center = (bounds.minimum + bounds.maximum) * 0.5f;
    const Vec3 extent = (bounds.maximum - bounds.minimum) * 0.5f;
    const Vec3 worldCenter{
        matrix.at(0, 0) * center.x + matrix.at(0, 1) * center.y + matrix.at(0, 2) * center.z + matrix.at(0, 3),
        matrix.at(1, 0) * center.x + matrix.at(1, 1) * center.y + matrix.at(1, 2) * center.z + matrix.at(1, 3),
        matrix.at(2, 0) * center.x + matrix.at(2, 1) * center.y + matrix.at(2, 2) * center.z + matrix.at(2, 3)};
    const Vec3 worldExtent{std::abs(matrix.at(0, 0)) * extent.x + std::abs(matrix.at(0, 1)) * extent.y +
                               std::abs(matrix.at(0, 2)) * extent.z,
                           std::abs(matrix.at(1, 0)) * extent.x + std::abs(matrix.at(1, 1)) * extent.y +
                               std::abs(matrix.at(1, 2)) * extent.z,
                           std::abs(matrix.at(2, 0)) * extent.x + std::abs(matrix.at(2, 1)) * extent.y +
                               std::abs(matrix.at(2, 2)) * extent.z};
    return {worldCenter - worldExtent, worldCenter + worldExtent};
}

// Single draws borrow the sorted queue (including skin matrices). Only real instance draws
// need a contiguous vector for the device API.
struct DrawBatch
{
    const RenderItem* first;
    std::vector<RenderItem> instances;
    std::uint32_t anyCascade;
    std::uint32_t allCascades;
};

struct BatchList
{
    std::vector<DrawBatch> batches;
    std::unordered_map<std::size_t, std::vector<std::size_t>> lookup;

    void add(const RenderItem& item)
    {
        if (!item.transparent && item.skinMatrices.empty() && item.mesh)
        {
            const auto key = std::hash<const void*>{}(item.mesh.get()) ^
                             (item.materialProxy ? item.materialProxy->valueHash
                                                 : std::hash<const void*>{}(item.material.get()));
            auto& candidates = lookup[key];
            for (const auto index : candidates)
            {
                auto& batch = batches[index];
                const auto& first = *batch.first;
                if (first.mesh != item.mesh || bool(first.materialProxy) != bool(item.materialProxy))
                    continue;
                if (item.materialProxy ? first.materialProxy->canonicalValueContent !=
                                             item.materialProxy->canonicalValueContent
                                       : first.material != item.material)
                    continue;
                if (batch.instances.empty())
                    batch.instances.push_back(first);
                batch.instances.push_back(item);
                batch.anyCascade |= item.shadowCascadeMask;
                batch.allCascades &= item.shadowCascadeMask;
                return;
            }
            candidates.push_back(batches.size());
        }
        batches.push_back({&item, {}, item.shadowCascadeMask, item.shadowCascadeMask});
    }
};

void drawSceneBatches(RenderDevice& device, const BatchList& list)
{
    for (const auto& batch : list.batches)
        if (batch.instances.empty())
            device.draw(*batch.first);
        else
            device.drawInstanced(batch.instances);
}

std::size_t drawCascade(RenderDevice& device, const BatchList& list, std::size_t cascade,
                        std::vector<RenderItem>& scratch)
{
    const auto bit = 1u << cascade;
    std::size_t count = 0;
    for (const auto& batch : list.batches)
    {
        if (!(batch.anyCascade & bit))
            continue;
        if (batch.instances.empty())
        {
            device.drawShadow(*batch.first);
            ++count;
            continue;
        }
        const auto* selected = &batch.instances;
        if (!(batch.allCascades & bit))
        {
            scratch.clear();
            for (const auto& item : batch.instances)
                if (item.shadowCascadeMask & bit)
                    scratch.push_back(item);
            selected = &scratch;
        }
        count += selected->size();
        if (selected->size() == 1)
            device.drawShadow(selected->front());
        else
            device.drawShadowInstanced(*selected);
    }
    return count;
}

template <typename T> struct FrameAssets
{
    std::unordered_map<std::string, std::shared_ptr<T>> cache;
    std::shared_ptr<T> load(ResourceManager& resources, const std::string& path)
    {
        auto [it, inserted] = cache.try_emplace(path);
        if (inserted)
            it->second = resources.load<T>(path);
        return it->second;
    }
};

float halton(std::uint64_t index, const std::uint32_t base)
{
    float result = 0.0f;
    float fraction = 1.0f;
    while (index > 0)
    {
        fraction /= static_cast<float>(base);
        result += fraction * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}
} // namespace

void Renderer::setLogger(Logger* logger)
{
    m_logger = logger;
}
void Renderer::setResourceManager(ResourceManager* resources)
{
    m_resources = resources;
    m_materialSystem = resources ? std::make_unique<MaterialSystem>(*resources) : nullptr;
    m_dynamicMaterials.clear();
}
void Renderer::setDynamicMaterial(Entity entity, std::shared_ptr<DynamicMaterialInstance> instance)
{
    if (instance)
        m_dynamicMaterials[entity] = std::move(instance);
    else
        m_dynamicMaterials.erase(entity);
}

bool Renderer::initialize(std::unique_ptr<RenderDevice> device)
{
    m_device = std::move(device);
    return m_device && m_device->initialize();
}

void Renderer::shutdown()
{
    m_renderQueue.clear();
    m_offscreenCasters.clear();
    m_lastLodSwitches = 0;
    m_lastCulled = 0;
    m_renderGraph.reset();
    m_previousObjects.clear();
    m_previousOccluders = 0;
    m_dynamicMaterials.clear();
    m_hasPreviousView = false;
    m_frameNumber = 0;
    if (m_device)
    {
        m_device->shutdown();
        m_device.reset();
    }
}

bool Renderer::pumpEvents()
{
    return m_device && m_device->pumpEvents();
}
const InputState& Renderer::GetInputState() const
{
    static const InputState empty{};
    return m_device ? m_device->GetInputState() : empty;
}

// 在提交 GPU 前拍平 ECS 数据，并在这里完成视锥、LOD、遮挡候选和材质资源解析。
void Renderer::buildRenderQueue(World& world)
{
    for (auto it = m_dynamicMaterials.begin(); it != m_dynamicMaterials.end();)
        if (!world.isAlive(it->first))
            it = m_dynamicMaterials.erase(it);
        else
            ++it;
    m_renderQueue.clear();
    m_offscreenCasters.clear();
    m_lastCulled = 0;
    m_lastLodSwitches = 0;
    Vec3 cameraPosition{0.0f, 0.0f, 5.0f};
    Vec3 cameraForward{0.0f, 0.0f, -1.0f};
    CameraComponent camera{};
    world.GetComponentManager().ForEach<CameraComponent>(
        [&](const Entity entity, CameraComponent& candidate)
        {
            if (!candidate.primary)
                return;
            camera = candidate;
            if (const auto* transform = world.GetComponent<TransformComponent>(entity))
            {
                cameraPosition = transform->position;
                const float pitch = degreesToRadians(transform->rotation.x);
                const float yaw = degreesToRadians(transform->rotation.y);
                cameraForward =
                    normalize({std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw)});
            }
        });
    if (m_cameraOverrideEnabled)
    {
        cameraPosition = m_cameraOverridePosition;
        camera.fov = m_cameraOverrideFov;
        const float pitch = degreesToRadians(m_cameraOverrideRotation.x),
                    yaw = degreesToRadians(m_cameraOverrideRotation.y);
        cameraForward = normalize({std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw)});
    }
    m_frameView.renderMode = m_cameraOverrideEnabled ? m_viewportRenderMode : ViewportRenderMode::Lit;
    m_frameView.cameraPosition = cameraPosition;
    m_frameView.environmentTexture =
        m_resources && !m_environmentPath.empty() ? m_resources->load<TextureResource>(m_environmentPath) : nullptr;
    m_frameView.environmentSky = m_resources && !m_environmentSkyPath.empty()
                                     ? m_resources->load<TextureResource>(m_environmentSkyPath)
                                     : nullptr;
    m_frameView.environmentIrradiance = m_resources && !m_environmentIrradiancePath.empty()
                                            ? m_resources->load<TextureResource>(m_environmentIrradiancePath)
                                            : nullptr;
    m_frameView.environmentPrefilter = m_resources && !m_environmentPrefilterPath.empty()
                                           ? m_resources->load<TextureResource>(m_environmentPrefilterPath)
                                           : m_frameView.environmentTexture;
    m_frameView.environmentBrdfLut = m_resources && !m_environmentBrdfPath.empty()
                                         ? m_resources->load<TextureResource>(m_environmentBrdfPath)
                                         : nullptr;
    m_frameView.view = lookAt(cameraPosition, cameraPosition + cameraForward, {0.0f, 1.0f, 0.0f});
    m_frameView.projection = perspective(camera.fov, m_device ? m_device->getAspectRatio() : 16.0f / 9.0f,
                                         camera.nearPlane, camera.farPlane);
    const Mat4 unjitteredProjection = m_frameView.projection;
    const Mat4 unjitteredViewProjection = unjitteredProjection * m_frameView.view;
    m_frameView.occlusionHistoryValid =
        m_hasPreviousView && matrixDifference(unjitteredViewProjection, m_previousUnjitteredViewProjection) < 0.000001f;
    m_frameView.resetTemporalHistory = !m_hasPreviousView || m_previousCameraOverride != m_cameraOverrideEnabled ||
                                       length(cameraPosition - m_previousCameraPosition) > 1.0f ||
                                       dot(cameraForward, m_previousCameraForward) < 0.95f ||
                                       matrixDifference(unjitteredProjection, m_previousProjection) > 0.00001f;
    const Vec2 viewport = m_device ? m_device->getViewportSize() : Vec2{1280.0f, 720.0f};
    if (viewport.x != m_previousViewport.x || viewport.y != m_previousViewport.y)
        m_frameView.resetTemporalHistory = true;
    m_frameView.occlusionHistoryValid &= !m_frameView.resetTemporalHistory;
    const std::uint64_t jitterIndex = m_frameNumber % 8 + 1;
    // 编辑和点选需要稳定投影；关闭 TAA 时不得继续抖动画面。
    m_frameView.temporalJitter = {};
    if (!m_cameraOverrideEnabled && m_device && m_device->usesTemporalJitter())
        m_frameView.temporalJitter = {(halton(jitterIndex, 2) - 0.5f) / std::max(1.0f, viewport.x),
                                      (halton(jitterIndex, 3) - 0.5f) / std::max(1.0f, viewport.y)};
    m_frameView.projection.at(0, 2) += m_frameView.temporalJitter.x * 2.0f;
    m_frameView.projection.at(1, 2) += m_frameView.temporalJitter.y * 2.0f;
    const Mat4 currentViewProjection = m_frameView.projection * m_frameView.view;
    m_frameView.previousViewProjection = m_hasPreviousView ? m_previousViewProjection : currentViewProjection;
    m_frameView.lightCount = 0;
    std::vector<RenderLight> renderLights;
    world.GetComponentManager().ForEach<LightComponent>(
        [&](const Entity entity, LightComponent& light)
        {
            if (m_frameView.lightCount >= static_cast<int>(FrameView::kMaxLights))
                return;
            const int index = m_frameView.lightCount++;
            RenderLight renderLight;
            renderLight.type =
                light.type == LightType::Point
                    ? RenderLightType::Point
                    : (light.type == LightType::Spot ? RenderLightType::Spot : RenderLightType::Directional);
            if (const auto* transform = world.GetComponent<TransformComponent>(entity))
                renderLight.position = transform->position;
            renderLight.direction = normalize(light.direction);
            renderLight.color = light.color;
            renderLight.intensity = light.intensity;
            renderLight.range = std::max(0.01f, light.range);
            renderLight.innerConeCosine = std::cos(degreesToRadians(std::clamp(light.innerConeAngle, 0.0f, 89.0f)));
            renderLight.outerConeCosine =
                std::cos(degreesToRadians(std::clamp(light.outerConeAngle, light.innerConeAngle, 89.0f)));
            m_frameView.lights[index] = renderLight;
            renderLights.push_back(renderLight);
            if (index == 0)
            {
                m_frameView.lightDirection = renderLight.direction;
                m_frameView.lightColor = light.color;
                m_frameView.lightIntensity = light.intensity;
            }
        });
    if (m_frameView.lightCount == 0)
    {
        m_frameView.lightCount = 1;
        RenderLight fallback;
        fallback.direction = m_frameView.lightDirection;
        fallback.color = m_frameView.lightColor;
        fallback.intensity = m_frameView.lightIntensity;
        m_frameView.lights[0] = fallback;
        renderLights.push_back(fallback);
    }
    m_frameView.clusteredLights = ClusteredLightBuilder::build(
        renderLights, m_frameView.view, m_frameView.projection, static_cast<std::uint32_t>(viewport.x),
        static_cast<std::uint32_t>(viewport.y), camera.nearPlane, camera.farPlane);
    const Vec3 lightDirection = normalize(m_frameView.lightDirection);
    const Vec3 shadowUp =
        std::abs(dot(lightDirection, Vec3{0.0f, 1.0f, 0.0f})) > 0.95f ? Vec3{0.0f, 0.0f, 1.0f} : Vec3{0.0f, 1.0f, 0.0f};
    const float shadowFar = std::min(camera.farPlane, 200.0f), splitLambda = 0.72f;
    float cascadeNear = camera.nearPlane;
    for (std::size_t cascade = 0; cascade < FrameView::kMaxShadowCascades; ++cascade)
    {
        const float fraction = static_cast<float>(cascade + 1) / static_cast<float>(FrameView::kMaxShadowCascades);
        const float logarithmic = camera.nearPlane * std::pow(shadowFar / camera.nearPlane, fraction);
        const float uniform = camera.nearPlane + (shadowFar - camera.nearPlane) * fraction;
        const float cascadeFar = logarithmic * splitLambda + uniform * (1.0f - splitLambda);
        const float centerDistance = (cascadeNear + cascadeFar) * 0.5f;
        const Vec3 focus = cameraPosition + cameraForward * centerDistance;
        const float vertical = cascadeFar * std::tan(degreesToRadians(camera.fov) * 0.5f);
        const float radius = std::ceil(
            std::sqrt(vertical * vertical * (1.0f + std::pow(m_device ? m_device->getAspectRatio() : 1.0f, 2.0f))) +
            (cascadeFar - cascadeNear) * 0.5f);
        Mat4 shadowProjection = orthographic(-radius, radius, -radius, radius, 0.1f, radius * 4.0f + 20.0f);
        const Mat4 shadowView = lookAt(focus - lightDirection * (radius * 2.0f + 5.0f), focus, shadowUp);
        const Mat4 shadowViewProjection = shadowProjection * shadowView;
        const float texelScale = FrameView::kShadowMapResolution * 0.5f;
        // 把固定世界原点的投影对齐到阴影像素，消除相机亚像素移动造成的阴影游动。
        for (std::size_t axis = 0; axis < 2; ++axis)
        {
            const float origin = shadowViewProjection.at(axis, 3) * texelScale;
            shadowProjection.at(axis, 3) += (std::round(origin) - origin) / texelScale;
        }
        m_frameView.shadowViewProjections[cascade] = shadowProjection * shadowView;
        m_frameView.shadowCascadeSplits[cascade] = cascadeFar;
        cascadeNear = cascadeFar;
    }
    m_frameView.lightViewProjection = m_frameView.shadowViewProjections[0];

    // Deduplicate ResourceManager locks and path normalization within this extraction only.
    FrameAssets<MeshResource> meshes;
    FrameAssets<MaterialResource> materials;
    FrameAssets<TextureResource> textures;
    std::unordered_map<std::string, std::shared_ptr<const MaterialRenderProxy>> staticProxies;
    std::size_t occluders = 0;
    world.GetComponentManager().ForEach<MeshComponent>(
        [&](const Entity entity, MeshComponent& meshComponent)
        {
            if (!m_resources)
                return;
            if (const auto* active = world.GetComponent<ActiveComponent>(entity); active && !active->active)
                return;
            auto loadTexture = [&](const std::string& path)
            { return path.empty() ? std::shared_ptr<TextureResource>{} : textures.load(*m_resources, path); };
            const Mat4 model = world.getWorldMatrix(entity);
            const Vec3 position{model.at(0, 3), model.at(1, 3), model.at(2, 3)};
            const Vec3 offset = position - cameraPosition;
            const float distance = length(offset);
            std::string meshPath = meshComponent.meshPath;
            if (const auto* lod = world.GetComponent<LodComponent>(entity))
            {
                if (distance >= lod->level2Distance && !lod->level2MeshPath.empty())
                {
                    meshPath = lod->level2MeshPath;
                    ++m_lastLodSwitches;
                }
                else if (distance >= lod->level1Distance && !lod->level1MeshPath.empty())
                {
                    meshPath = lod->level1MeshPath;
                    ++m_lastLodSwitches;
                }
            }
            auto mesh = meshes.load(*m_resources, meshPath);
            if (!mesh)
                return;
            const Aabb bounds = transformBounds(mesh->GetBounds(), model);
            const auto* animation = world.GetComponent<AnimationComponent>(entity);
            // 蒙皮可能超出静态网格包围盒；没有动态包围盒时保守保留，避免动画被误剔除。
            const bool skinned = animation && !animation->skinMatrices.empty();
            const bool sceneVisible = skinned || intersectsFrustum(bounds, unjitteredViewProjection);
            std::uint32_t cascadeMask = 0;
            for (std::size_t i = 0; i < m_frameView.shadowViewProjections.size(); ++i)
                if (skinned || intersectsFrustum(bounds, m_frameView.shadowViewProjections[i]))
                    cascadeMask |= 1u << i;
            if (!sceneVisible)
                ++m_lastCulled;
            if (!sceneVisible && !cascadeMask)
                return;
            const auto& path = meshComponent.materialPath;
            auto material = materials.load(*m_resources, path);
            std::shared_ptr<const MaterialRenderProxy> proxy;
            if (const auto dynamic = m_dynamicMaterials.find(entity); dynamic != m_dynamicMaterials.end())
                proxy = m_materialSystem->BuildProxy(path, dynamic->second.get());
            else
            {
                auto [it, inserted] = staticProxies.try_emplace(path);
                if (inserted)
                    it->second = m_materialSystem->BuildProxy(path);
                proxy = it->second;
            }
            const bool transparent = proxy && proxy->state.blendMode == MaterialBlendMode::Alpha;
            RenderItem item;
            item.entity = entity;
            item.distanceToCamera = distance;
            item.model = model;
            item.shadowCascadeMask = cascadeMask;
            const auto previous = m_previousObjects.find(entity);
            const bool known = m_hasPreviousView && previous != m_previousObjects.end();
            item.previousModel = known ? previous->second.model : item.model;
            // Previous depth is unsafe after an occluder moves, changes geometry/material or disappears.
            // A skinned pose can change even when its model matrix is constant.
            if (sceneVisible && !transparent)
            {
                ++occluders;
                if (!known || !previous->second.wroteDepth || skinned || !proxy ||
                    previous->second.meshVersion != mesh->getContentVersion() || previous->second.proxy.lock() != proxy ||
                    previous->second.model.data != model.data)
                    m_frameView.occlusionHistoryValid = false;
            }
            item.worldBounds = bounds;
            if (animation)
                item.skinMatrices = animation->skinMatrices;
            item.mesh = std::move(mesh);
            item.materialProxy = std::move(proxy);
            item.transparent = transparent;
            if (material)
            {
                item.texture = loadTexture(material->GetTexturePath());
                item.normalTexture = loadTexture(material->GetNormalTexturePath());
                item.metallicTexture = loadTexture(material->GetMetallicTexturePath());
                item.roughnessTexture = loadTexture(material->GetRoughnessTexturePath());
                item.aoTexture = loadTexture(material->GetAoTexturePath());
                item.emissiveTexture = loadTexture(material->GetEmissiveTexturePath());
                item.packedTexture = loadTexture(material->GetPackedTexturePath());
            }
            item.material = std::move(material);
            if (sceneVisible)
                m_renderQueue.addItem(std::move(item));
            else
                m_offscreenCasters.push_back(std::move(item));
        });
    if (occluders != m_previousOccluders)
        m_frameView.occlusionHistoryValid = false;
    m_renderQueue.sort();
    // A queue built for inspection alone must never authorize sampling unwritten history.
    m_hasPreviousView = false;
    m_previousOccluders = occluders;
    m_previousViewport = viewport;
    m_previousViewProjection = currentViewProjection;
    m_previousUnjitteredViewProjection = unjitteredViewProjection;
    m_previousProjection = unjitteredProjection;
    m_previousCameraPosition = cameraPosition;
    m_previousCameraForward = cameraForward;
    m_previousCameraOverride = m_cameraOverrideEnabled;
    m_previousObjects.clear();
    for (const auto& item : m_renderQueue.GetItems())
        m_previousObjects.emplace(item.entity, PreviousObject{item.model, item.mesh->getContentVersion(),
                                                              item.materialProxy, !item.transparent});
    for (const auto& item : m_offscreenCasters)
        m_previousObjects.emplace(item.entity, PreviousObject{item.model, item.mesh->getContentVersion(),
                                                              item.materialProxy, false});
}

// 每帧重建 RenderGraph，明确表达阴影、深度层级、场景、GTAO、Bloom、TAA 和色调映射的依赖。
void Renderer::renderFrame(World& world)
{
    if (!m_device)
        return;
    const auto totalStart = std::chrono::steady_clock::now();
    const RenderPath path = m_renderPath == RenderPath::Deferred && m_viewportRenderMode == ViewportRenderMode::Lit &&
                                    m_device->supportsDeferredRendering()
                                ? RenderPath::Deferred
                                : RenderPath::Forward;
    if (path != m_activeRenderPath)
    {
        m_hasPreviousView = false;
        m_activeRenderPath = path;
    }
    buildRenderQueue(world);
    FrameProfile profile;
    BatchList deferred, forward, shadow;
    for (const auto& item : m_renderQueue.GetItems())
    {
        const auto& proxy = item.materialProxy;
        if (path == RenderPath::Deferred && !item.transparent && proxy && proxy->compiled &&
            proxy->legacyShaderPath.empty())
            deferred.add(item);
        else
            forward.add(item);
        if (item.shadowCascadeMask)
            shadow.add(item);
    }
    for (const auto& item : m_offscreenCasters)
        shadow.add(item);
    std::vector<RenderItem> cascadeScratch;
    const auto particles = m_vfxSystem ? m_vfxSystem->BuildParticleList() : std::vector<Particle>{};
    const auto gpuEmitters = m_vfxSystem ? m_vfxSystem->BuildGpuEmitterList() : std::vector<GpuParticleEmitter>{};
    const auto queueEnd = std::chrono::steady_clock::now();

    RenderGraph graph;
    std::array<RenderGraphResourceHandle, FrameView::kMaxShadowCascades> shadows;
    for (std::size_t i = 0; i < shadows.size(); ++i)
        shadows[i] = graph.createResource({RenderGraphResourceType::Texture, "ShadowCascade" + std::to_string(i),
                                           FrameView::kShadowMapResolution, FrameView::kShadowMapResolution, 1, 1});
    const Vec2 viewport = m_device->getViewportSize();
    const auto width = static_cast<std::uint32_t>(std::max(1.0f, viewport.x));
    const auto height = static_cast<std::uint32_t>(std::max(1.0f, viewport.y));
    const auto screen = [&](const char* name, std::uint32_t format)
    { return RenderGraphResourceDesc{RenderGraphResourceType::Texture, name, width, height, 1, format}; };
    const auto hdr = graph.createResource(screen("SceneHDR", 2));
    const auto ambient = graph.createResource(screen("SceneAmbient", 2));
    const auto depth = graph.createResource(screen("SceneDepth", 3));
    const auto velocity = graph.createResource(screen("MotionVectors", 4));
    // Both backends sample the previous pyramid during culling, then overwrite it after geometry.
    const auto hzb = graph.importResource({RenderGraphResourceType::Texture, "HierarchicalDepth",
                                           (width + 1) / 2, (height + 1) / 2, 1, 5});
    const auto gtao = graph.createResource({RenderGraphResourceType::Texture, "GTAO", std::max(1u, width / 2),
                                            std::max(1u, height / 2), 1, 6});
    // Model the RGBA16F base level. Smaller bloom levels are private to the backend.
    const auto halfHdr = [&](const char* name)
    {
        return graph.createResource({RenderGraphResourceType::Texture, name, std::max(1u, width / 2),
                                     std::max(1u, height / 2), 1, 2});
    };
    const auto gtaoRaw = halfHdr("GTAORaw");
    const auto bloom = halfHdr("BloomLevel0");
    // Each temporal slot groups the backend's color + depth pair. Tone mapping reads the new color.
    const auto history = graph.importResource(screen("TemporalHistoryColorDepth", 8));
    const auto resolved = graph.importResource(screen("TemporalResolvedColorDepth", 8));
    const auto output = graph.importResource(screen("SceneOutput", 7));

    for (std::size_t cascade = 0; cascade < shadows.size(); ++cascade)
        graph.addPass({"Shadow Cascade " + std::to_string(cascade),
                       {},
                       {shadows[cascade]},
                       [&, cascade]
                       {
                           m_device->beginShadowPass(m_frameView, cascade);
                           profile.shadowCasters[cascade] = drawCascade(*m_device, shadow, cascade, cascadeScratch);
                           m_device->endShadowPass();
                       }});
    const auto drawForward = [&]
    {
        drawSceneBatches(*m_device, forward);
        m_device->drawParticles(particles);
        m_device->drawGpuParticles(gpuEmitters);
    };
    const auto setupScene = [&]
    {
        m_device->beginFrame(m_frameView);
        m_device->drawSkybox();
    };
    const auto sceneStart = graph.getPassCount();
    if (path == RenderPath::Deferred)
    {
        std::array<RenderGraphResourceHandle, 4> surface;
        const char* names[] = {"GBufferBaseColorOpacity", "GBufferNormalRoughness", "GBufferEmissiveMetallic",
                               "GBufferMaterialFlags"};
        for (std::size_t i = 0; i < surface.size(); ++i)
            surface[i] = graph.createResource(screen(names[i], i == 3 ? 102u : 101u));
        graph.addPass({"Scene Setup", {}, {hdr, ambient, depth, velocity}, setupScene});
        graph.addPass({"GBuffer Geometry",
                       {depth, hzb},
                       {surface[0], surface[1], surface[2], surface[3], depth, velocity},
                       [&]
                       {
                           m_device->beginGBufferPass();
                           drawSceneBatches(*m_device, deferred);
                           m_device->endGBufferPass();
                       }});
        graph.addPass({"Deferred Lighting",
                       {surface[0], surface[1], surface[2], surface[3], depth, shadows[0], shadows[1], shadows[2]},
                       {hdr, ambient},
                       [&] { m_device->executeDeferredLighting(); }});
        graph.addPass({"Forward Compatibility",
                       {hdr, ambient, depth, velocity, hzb, shadows[0], shadows[1], shadows[2]},
                       {hdr, ambient, depth, velocity},
                       drawForward});
    }
    else
    {
        graph.addPass({"Forward+ Scene",
                       {shadows[0], shadows[1], shadows[2], hzb},
                       {hdr, ambient, depth, velocity},
                       [&]
                       {
                           setupScene();
                           drawForward();
                       }});
    }
    const auto postStart = graph.getPassCount();
    graph.addPass({"GPU HZB", {depth}, {hzb},
                   [&] { m_device->executePostProcess(PostProcessPass::HierarchicalDepth); }, true});
    graph.addPass({"GTAO", {depth}, {gtaoRaw, gtao}, [&]
                   {
                       const auto* raw = graph.getLifetime(gtaoRaw);
                       const auto* base = graph.getLifetime(bloom);
                       m_device->executeGtao(raw && base && raw->aliasSlot != 0 && raw->aliasSlot == base->aliasSlot);
                   }});
    graph.addPass({"Bloom Pyramid", {hdr}, {bloom}, [&] { m_device->executePostProcess(PostProcessPass::Bloom); }});
    graph.addPass({"Motion Vector TAA", {hdr, ambient, depth, velocity, gtao, bloom, history}, {resolved},
                   [&] { m_device->executePostProcess(PostProcessPass::TemporalResolve); }, true});
    graph.addPass({"Tone Map", {resolved}, {output}, [&] { m_device->executePostProcess(PostProcessPass::ToneMap); },
                   true});
    // 复古像素化作为独立通道追加在 ToneMap 之后：只影响最终 LDR 画面，
    // 不参与 TAA/Bloom 的历史缓冲，因此可以在运行时任意开关而不产生重影。
    if (m_device->isRetroPostProcessEnabled())
    {
        const auto retroOutput = graph.importResource(screen("RetroOutput", 7));
        graph.addPass({"Retro Pixelate", {output}, {retroOutput},
                       [&] { m_device->executePostProcess(PostProcessPass::Pixelate); }, true});
    }
    const auto drawRuntimeUi = [&]
    {
        if (m_uiSystem)
        {
            m_uiSystem->setViewportSize(viewport.x, viewport.y);
            m_device->drawUi(m_uiSystem->BuildDrawList());
        }
    };
    std::string graphError;
    const auto drawStart = m_device->getSubmittedDrawCount();
    const bool compiled = graph.compile(&graphError);
    const auto graphReady = std::chrono::steady_clock::now();
    const bool rendered = compiled && graph.execute(&graphError, &profile.passMilliseconds);
    graph.releaseCallbacks();
    m_hasPreviousView = rendered;
    if (!rendered && m_logger)
        m_logger->error(graphError);
    ++m_frameNumber;

    // Always finish UI and presentation so the editor can report a failed pass and process input.
    const auto uiStart = std::chrono::steady_clock::now();
    drawRuntimeUi();
    m_device->endFrame();
    profile.submittedDraws = static_cast<std::size_t>(m_device->getSubmittedDrawCount() - drawStart);
    if (m_overlayCallback)
        m_overlayCallback();
    m_device->present();
    const auto frameEnd = std::chrono::steady_clock::now();
    // The overlay reads the previous completed graph and its matching profile together.
    m_renderGraph = std::move(graph);
    if (path == RenderPath::Deferred && !m_device->supportsDeferredRendering())
    {
        m_activeRenderPath = RenderPath::Forward;
        m_hasPreviousView = false;
    }
    const auto milliseconds = [](const auto start, const auto end)
    { return std::chrono::duration<float, std::milli>(end - start).count(); };
    profile.queueMilliseconds = milliseconds(totalStart, queueEnd);
    profile.graphBuildMilliseconds = milliseconds(queueEnd, graphReady);
    for (std::size_t i = 0; i < profile.passMilliseconds.size(); ++i)
    {
        if (i < sceneStart)
            profile.shadowMilliseconds += profile.passMilliseconds[i];
        else if (i < postStart)
            profile.sceneMilliseconds += profile.passMilliseconds[i];
        else
            profile.postMilliseconds += profile.passMilliseconds[i];
    }
    profile.uiPresentMilliseconds = milliseconds(uiStart, frameEnd);
    profile.totalMilliseconds = milliseconds(totalStart, frameEnd);
    profile.graphPasses = m_renderGraph.getPassCount();
    profile.graphPhysicalResources = m_renderGraph.getPhysicalResourceCount();
    profile.clusteredLightReferences = m_frameView.clusteredLights.lightIndices.size();
    profile.sceneBatches = deferred.batches.size() + forward.batches.size();
    m_lastDrawCalls = profile.submittedDraws;
    if (m_device->getBackend() == RenderBackend::Null)
    {
        // Preserve the legacy submission estimate for headless callers without a GPU counter.
        m_lastDrawCalls = profile.sceneBatches + particles.size();
        for (const auto& emitter : gpuEmitters)
            m_lastDrawCalls += emitter.settings.maximumParticles;
    }
    m_lastFrameProfile = std::move(profile);
    if (m_logger && (m_frameNumber == 1 || m_frameNumber % 300 == 0))
        m_logger->debug("RenderFrame draw calls: " + std::to_string(m_lastFrameProfile.submittedDraws));
}

std::size_t Renderer::getLastDrawCallCount() const
{
    return m_lastDrawCalls;
}
const FrameView& Renderer::GetFrameView() const
{
    return m_frameView;
}
RenderDevice* Renderer::getDevice()
{
    return m_device.get();
}
void Renderer::setMouseCapture(const bool captured)
{
    if (m_device)
        m_device->setMouseCapture(captured);
}
bool Renderer::isMouseCaptured() const
{
    return m_device && m_device->isMouseCaptured();
}
void Renderer::setRetroPostProcess(const bool enabled, const float blockSize, const float colorLevels)
{
    if (m_device)
        m_device->setRetroPostProcess(enabled, blockSize, colorLevels);
}
bool Renderer::isRetroPostProcessEnabled() const
{
    return m_device && m_device->isRetroPostProcessEnabled();
}
float Renderer::getRetroBlockSize() const
{
    return m_device ? m_device->getRetroBlockSize() : 3.0f;
}
float Renderer::getRetroColorLevels() const
{
    return m_device ? m_device->getRetroColorLevels() : 32.0f;
}
void Renderer::setOverlayCallback(std::function<void()> callback)
{
    m_overlayCallback = std::move(callback);
}
void Renderer::setUiSystem(UISystem* uiSystem)
{
    m_uiSystem = uiSystem;
}
void Renderer::setVfxSystem(VfxSystem* vfxSystem)
{
    m_vfxSystem = vfxSystem;
}
std::size_t Renderer::getLastCulledCount() const
{
    return m_lastCulled;
}
std::size_t Renderer::getLastLodSwitchCount() const
{
    return m_lastLodSwitches;
}
const FrameProfile& Renderer::GetLastFrameProfile() const
{
    return m_lastFrameProfile;
}
const RenderGraph& Renderer::GetLastRenderGraph() const
{
    return m_renderGraph;
}
void Renderer::setRenderPath(RenderPath path)
{
    if (m_renderPath != path)
    {
        m_renderPath = path;
        m_hasPreviousView = false;
    }
}

void Renderer::setViewportRenderMode(ViewportRenderMode mode)
{
    if (m_viewportRenderMode != mode)
        m_hasPreviousView = false;
    m_viewportRenderMode = mode;
}

void Renderer::setCameraOverride(const bool enabled, const Vec3& position, const Vec3& rotation, const float fov)
{
    m_cameraOverrideEnabled = enabled;
    m_cameraOverridePosition = position;
    m_cameraOverrideRotation = rotation;
    m_cameraOverrideFov = fov;
}
void Renderer::setEnvironmentPath(std::string path)
{
    m_environmentPath = std::move(path);
    m_environmentSkyPath = m_environmentPath;
    m_environmentIrradiancePath.clear();
    m_environmentPrefilterPath.clear();
    m_environmentBrdfPath.clear();
    if (std::filesystem::path(m_environmentPath).extension() != ".env")
        return;
    std::istringstream input(PlatformFile::readAllText(m_environmentPath));
    std::string magic, token, value;
    int version = 0;
    if (!(input >> magic >> version) || magic != "TINY_ENV" || version != 1)
        return;
    const auto root = std::filesystem::path(m_environmentPath).parent_path();
    while (input >> token >> std::quoted(value))
    {
        const std::string resolved = (root / value).lexically_normal().generic_string();
        if (token == "irradiance")
            m_environmentIrradiancePath = resolved;
        else if (token == "sky")
            m_environmentSkyPath = resolved;
        else if (token == "prefilter")
            m_environmentPrefilterPath = resolved;
        else if (token == "brdf")
            m_environmentBrdfPath = resolved;
    }
    m_environmentPath.clear();
}
} // namespace tinyengine
