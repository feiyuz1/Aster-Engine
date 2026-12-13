// 文件：src/render/render_graph.cpp
// 作用：描述渲染通道及资源依赖，负责编译顺序、资源别名和执行。
// 约定：GPU 对象只应在拥有图形上下文的线程创建、使用和销毁。
// 类型：实现文件。

#include "tinyengine/render/render_graph.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iterator>
#include <numeric>
#include <queue>
#include <unordered_set>

namespace tinyengine
{
namespace
{
bool compatibleForAliasing(const RenderGraphResourceDesc& left, const RenderGraphResourceDesc& right)
{
    return left.transient && right.transient && !left.external && !right.external && left.type == right.type &&
           left.width == right.width && left.height == right.height && left.depth == right.depth &&
           left.format == right.format;
}
} // namespace

RenderGraphResourceHandle RenderGraph::createResource(RenderGraphResourceDesc desc)
{
    desc.external = false;
    m_resources.push_back(std::move(desc));
    m_compiled = false;
    return {static_cast<std::uint32_t>(m_resources.size())};
}

RenderGraphResourceHandle RenderGraph::importResource(RenderGraphResourceDesc desc)
{
    desc.external = true;
    desc.transient = false;
    m_resources.push_back(std::move(desc));
    m_compiled = false;
    return {static_cast<std::uint32_t>(m_resources.size())};
}

std::size_t RenderGraph::addPass(RenderGraphPassDesc pass)
{
    m_passes.push_back(std::move(pass));
    m_compiled = false;
    return m_passes.size() - 1;
}

// 从读写关系建立有向依赖并做拓扑排序，同时计算瞬时资源的首末使用通道以便复用物理槽。
bool RenderGraph::compile(std::string* error)
{
    m_compiled = false;
    if (error)
        error->clear();
    m_executionOrder.clear();
    m_lifetimes.assign(m_resources.size(), {});
    m_physicalResourceCount = 0;
    const auto fail = [&](const std::string& message)
    {
        if (error)
            *error = message;
        return false;
    };
    if (m_passes.empty())
    {
        m_compiled = true;
        return true;
    }

    const std::size_t passCount = m_passes.size();
    std::vector<std::unordered_set<std::size_t>> edges(passCount);
    std::vector<std::size_t> indegrees(passCount, 0);
    std::vector<std::vector<std::size_t>> writers(m_resources.size());

    const auto addEdge = [&](const std::size_t from, const std::size_t to)
    {
        if (from != to && edges[from].insert(to).second)
            ++indegrees[to];
    };
    // 先收集所有写者。对同一资源的多次写入按声明顺序定义版本，避免把更新误排到初始化之前。
    for (std::size_t passIndex = 0; passIndex < passCount; ++passIndex)
    {
        const auto& pass = m_passes[passIndex];
        if (pass.name.empty())
            return fail("RenderGraph pass name cannot be empty");
        for (const auto handle : pass.writes)
        {
            if (!isValid(handle))
                return fail("RenderGraph pass '" + pass.name + "' writes an invalid resource");
            auto& versions = writers[handle.id - 1];
            if (!versions.empty())
            {
                if (versions.back() == passIndex)
                    continue;
                addEdge(versions.back(), passIndex);
            }
            versions.push_back(passIndex);
        }
    }
    for (std::size_t passIndex = 0; passIndex < passCount; ++passIndex)
    {
        const auto& pass = m_passes[passIndex];
        for (const auto handle : pass.reads)
        {
            if (!isValid(handle))
                return fail("RenderGraph pass '" + pass.name + "' reads an invalid resource");
            const std::size_t resource = handle.id - 1;
            const auto& versions = writers[resource];
            auto next = std::lower_bound(versions.begin(), versions.end(), passIndex);
            // 导入资源在首次写入前读取帧外旧值（例如上一帧 HZB）。内部资源则等待首个生产者。
            if (next == versions.begin() && !m_resources[resource].external)
            {
                if (next == versions.end() || *next == passIndex)
                    return fail("RenderGraph pass '" + pass.name + "' reads resource '" + m_resources[resource].name +
                                "' before it is written");
                ++next;
            }
            if (next != versions.begin())
                addEdge(*std::prev(next), passIndex);
            if (next != versions.end())
                addEdge(passIndex, *next);
        }
    }

    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    for (std::size_t pass = 0; pass < passCount; ++pass)
        if (indegrees[pass] == 0)
            ready.push(pass);
    while (!ready.empty())
    {
        const std::size_t pass = ready.top();
        ready.pop();
        m_executionOrder.push_back(pass);
        for (const std::size_t dependent : edges[pass])
            if (--indegrees[dependent] == 0)
                ready.push(dependent);
    }
    if (m_executionOrder.size() != passCount)
    {
        m_executionOrder.clear();
        const auto blocked = std::find_if(indegrees.begin(), indegrees.end(), [](auto n) { return n != 0; });
        return fail("RenderGraph contains a dependency cycle blocking pass '" +
                    m_passes[blocked - indegrees.begin()].name + "'");
    }

    // 生命周期使用拓扑序中的位置。Pass 索引仍用于查询描述及计时。
    for (auto& lifetime : m_lifetimes)
        lifetime.firstPass = passCount;
    for (std::size_t position = 0; position < passCount; ++position)
    {
        const auto& pass = m_passes[m_executionOrder[position]];
        const auto touch = [&](RenderGraphResourceHandle handle)
        {
            auto& lifetime = m_lifetimes[handle.id - 1];
            lifetime.firstPass = std::min(lifetime.firstPass, position);
            lifetime.lastPass = position;
        };
        for (const auto handle : pass.reads)
            touch(handle);
        for (const auto handle : pass.writes)
            touch(handle);
    }

    struct AliasSlot
    {
        RenderGraphResourceDesc desc;
        std::size_t lastPass = 0;
        std::uint32_t id = 0;
    };
    // 分配顺序取决于首次使用时间，与资源声明顺序无关。
    std::vector<std::size_t> resources(m_resources.size());
    std::iota(resources.begin(), resources.end(), 0);
    std::stable_sort(resources.begin(), resources.end(), [&](auto a, auto b)
                     { return m_lifetimes[a].firstPass < m_lifetimes[b].firstPass; });
    std::vector<AliasSlot> slots;
    for (const auto resource : resources)
    {
        auto& lifetime = m_lifetimes[resource];
        if (lifetime.firstPass == passCount)
        {
            lifetime.firstPass = lifetime.lastPass = 0;
            continue;
        }
        if (m_resources[resource].external || !m_resources[resource].transient)
        {
            lifetime.aliasSlot = static_cast<std::uint32_t>(++m_physicalResourceCount);
            continue;
        }
        auto reusable = std::find_if(slots.begin(), slots.end(),
                                     [&](const AliasSlot& slot) {
                                         return slot.lastPass < lifetime.firstPass &&
                                                compatibleForAliasing(slot.desc, m_resources[resource]);
                                     });
        if (reusable == slots.end())
        {
            const std::uint32_t id = static_cast<std::uint32_t>(++m_physicalResourceCount);
            slots.push_back({m_resources[resource], lifetime.lastPass, id});
            lifetime.aliasSlot = id;
        }
        else
        {
            reusable->lastPass = lifetime.lastPass;
            lifetime.aliasSlot = reusable->id;
        }
    }
    m_compiled = true;
    if (error)
        error->clear();
    return true;
}

// 执行阶段不再改变图结构；通道异常被转换为带通道名的错误，避免丢失 GPU 工作上下文。
bool RenderGraph::execute(std::string* error, std::vector<float>* passMilliseconds) const
{
    if (!m_compiled)
    {
        if (error)
            *error = "RenderGraph must be compiled before execution";
        return false;
    }
    if (passMilliseconds)
        passMilliseconds->assign(m_passes.size(), 0.0f);
    using Clock = std::chrono::steady_clock;
    for (const std::size_t passIndex : m_executionOrder)
    {
        const auto& pass = m_passes[passIndex];
        const auto start = passMilliseconds ? Clock::now() : Clock::time_point{};
        try
        {
            if (pass.execute)
                pass.execute();
        }
        catch (const std::exception& exception)
        {
            if (error)
                *error = "RenderGraph pass '" + pass.name + "' failed: " + exception.what();
            return false;
        }
        catch (...)
        {
            if (error)
                *error = "RenderGraph pass '" + pass.name + "' failed with an unknown exception";
            return false;
        }
        if (passMilliseconds)
            (*passMilliseconds)[passIndex] = std::chrono::duration<float, std::milli>(Clock::now() - start).count();
    }
    if (error)
        error->clear();
    return true;
}

void RenderGraph::releaseCallbacks()
{
    for (auto& pass : m_passes)
        pass.execute = {};
    m_compiled = false;
}

const RenderGraphPassDesc* RenderGraph::getPass(std::size_t index) const
{
    return index < m_passes.size() ? &m_passes[index] : nullptr;
}

void RenderGraph::reset()
{
    m_resources.clear();
    m_passes.clear();
    m_lifetimes.clear();
    m_executionOrder.clear();
    m_physicalResourceCount = 0;
    m_compiled = false;
}

const std::vector<std::size_t>& RenderGraph::GetExecutionOrder() const
{
    return m_executionOrder;
}

const RenderGraphResourceDesc* RenderGraph::getResource(const RenderGraphResourceHandle handle) const
{
    return isValid(handle) ? &m_resources[handle.id - 1] : nullptr;
}

const RenderGraphResourceLifetime* RenderGraph::getLifetime(const RenderGraphResourceHandle handle) const
{
    return isValid(handle) && m_lifetimes.size() == m_resources.size() ? &m_lifetimes[handle.id - 1] : nullptr;
}

std::size_t RenderGraph::getPassCount() const
{
    return m_passes.size();
}

std::size_t RenderGraph::getPhysicalResourceCount() const
{
    return m_physicalResourceCount;
}

bool RenderGraph::isValid(const RenderGraphResourceHandle handle) const
{
    return handle.id > 0 && handle.id <= m_resources.size();
}
} // namespace tinyengine
