#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace tinyengine
{
// 资源原地重载后路径和指针可能不变，缓存按成功加载时发布的版本区分新旧内容。
struct GpuCacheKey
{
    std::uint64_t contentVersion;
    std::uint64_t textureVersion = 0;
    bool srgb = false;
    bool operator==(const GpuCacheKey&) const = default;
};

struct GpuCacheKeyHash
{
    std::size_t operator()(const GpuCacheKey& key) const noexcept
    {
        return std::hash<std::uint64_t>{}(key.contentVersion ^ (key.textureVersion * 0x9e3779b97f4a7c15ULL) ^
                                          (key.srgb ? 0x85ebca6bULL : 0ULL));
    }
};

template <typename Entry> using GpuCache = std::unordered_map<GpuCacheKey, Entry, GpuCacheKeyHash>;

// 只在后端的安全帧边界回收。网格与纹理共用一个访问序列和预算，按最久未使用的顺序淘汰。
template <class MeshMap, class TextureMap, class ReleaseMesh, class ReleaseTexture>
void trimGpuCaches(MeshMap& meshes, TextureMap& textures, std::size_t budget, bool flush,
                   ReleaseMesh releaseMesh, ReleaseTexture releaseTexture)
{
    std::size_t resident = 0;
    const auto retire = [&](auto& cache, auto release)
    {
        for (auto it = cache.begin(); it != cache.end();)
        {
            const auto owner = it->second.owner.lock();
            if (flush || !owner || !owner->isReady() || owner->getContentVersion() != it->first.contentVersion)
            {
                release(it->second);
                it = cache.erase(it);
            }
            else
            {
                resident += it->second.byteSize;
                ++it;
            }
        }
    };
    retire(meshes, releaseMesh);
    retire(textures, releaseTexture);
    if (resident <= budget)
        return;

    struct Candidate
    {
        std::uint64_t lastUse;
        GpuCacheKey key;
        bool mesh;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(meshes.size() + textures.size());
    for (const auto& [key, mesh] : meshes)
        candidates.push_back({mesh.lastUse, key, true});
    for (const auto& [key, texture] : textures)
        candidates.push_back({texture.lastUse, key, false});
    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.lastUse < b.lastUse; });
    const auto evict = [&](auto& cache, const GpuCacheKey& key, auto release)
    {
        const auto it = cache.find(key);
        resident -= it->second.byteSize;
        release(it->second);
        cache.erase(it);
    };
    for (const auto& candidate : candidates)
    {
        if (candidate.mesh)
            evict(meshes, candidate.key, releaseMesh);
        else
            evict(textures, candidate.key, releaseTexture);
        if (resident <= budget)
            break;
    }
}
} // namespace tinyengine
