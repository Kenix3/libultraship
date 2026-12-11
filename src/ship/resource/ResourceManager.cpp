#include "ship/resource/ResourceManager.h"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include "ship/resource/File.h"
#include "ship/resource/archive/Archive.h"
#include <algorithm>
#include <thread>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "ship/utils/StringHelper.h"
#include "ship/utils/Utils.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/security/Keystore.h"
#include "ship/thread/ThreadPool.h"
#include "ship/thread/OffPoolFinalizer.h"

namespace Ship {

ResourceFilter::ResourceFilter(const std::list<std::string>& includeMasks, const std::list<std::string>& excludeMasks,
                               const uintptr_t owner, const std::shared_ptr<Archive> parent)
    : IncludeMasks(includeMasks), ExcludeMasks(excludeMasks), Owner(owner), Parent(parent) {
}

ResourceManager::ResourceManager(std::shared_ptr<ThreadPool> threadPool, std::shared_ptr<Keystore> keystore)
    : Component("ResourceManager"), mThreadPool(std::move(threadPool)), mKeystore(std::move(keystore)) {
}

namespace {
thread_local const void* sCurrentDisposalLane = nullptr;

template <typename Result> std::shared_future<Result> ReadyFuture(Result result = {}) {
    std::promise<Result> promise;
    promise.set_value(std::move(result));
    return promise.get_future().share();
}

bool HasOtrSignature(const char* name) {
    return strncmp(name, "__OTR__", 7) == 0;
}

ResourceIdentifier NormalizeLoadRequest(ResourceIdentifier identifier, std::shared_ptr<ResourceInitData>& initData) {
    while (identifier.IsPath() && HasOtrSignature(identifier.GetPath().c_str())) {
        identifier.SetPath(identifier.GetPath().substr(7));
        // The signed-path LoadResource/Async overload has always used file metadata.
        initData.reset();
    }
    return identifier;
}
} // namespace

thread_local ResourceManager::Operation* ResourceManager::Operation::sCurrent = nullptr;

ResourceManager::Operation::Operation(ResourceManager& manager) {
    const std::lock_guard lock(manager.mState->Mutex);
    if (manager.mState->Phase == Lifecycle::Open) {
        BeginLocked(manager, manager.weak_from_this().lock());
    }
}

ResourceManager::Operation::Operation(LifecycleState& state, const std::weak_ptr<Component>& owner, size_t jobId) {
    const std::lock_guard lock(state.Mutex);
    const auto job = state.PendingJobs.find(jobId);
    if (state.Phase != Lifecycle::Open || job == state.PendingJobs.end()) {
        return;
    }
    if (auto component = owner.lock()) {
        auto& manager = static_cast<ResourceManager&>(*component);
        mJob = std::move(job->second);
        state.PendingJobs.erase(job);
        BeginLocked(manager, std::move(component));
    }
}

void ResourceManager::Operation::BeginLocked(ResourceManager& manager, std::shared_ptr<Component> owner) {
    ++manager.mState->ActiveOperations;
    ++manager.mState->LiveLeases;
    Deps = manager.mDependencies;
    mKeepAlive = std::move(owner);
    mManager = &manager;
    mPrevious = std::exchange(sCurrent, this);
}

ResourceManager::Operation::~Operation() {
    if (!mManager) {
        return;
    }
    // A job payload can run destructors that call this manager again.
    mJob = {};
    sCurrent = mPrevious;
    auto state = mManager->mState;
    mManager->FinishOperation();
    Deps = {};
    mKeepAlive.reset();

    // Context's owner can proceed once the lease has released both the snapshots and
    // the manager. The state remains live even if resetting the owner destroyed it.
    const std::lock_guard lock(state->Mutex);
    if (--state->LiveLeases == 0) {
        state->Retired.notify_all();
    }
}

ResourceManager::Operation::operator bool() const {
    return mManager != nullptr;
}

bool ResourceManager::Operation::HasCurrent() {
    return sCurrent != nullptr;
}

bool ResourceManager::Operation::IsCurrent(const ResourceManager& manager) {
    for (auto* operation = sCurrent; operation != nullptr; operation = operation->mPrevious) {
        if (operation->mManager == &manager) {
            return true;
        }
    }
    return false;
}

void ResourceManager::Operation::Run() {
    mJob->Job(mManager, Deps);
}

bool ResourceManager::IsOnExecutor() const {
    return mThreadPool && BS::this_thread::get_pool() == mThreadPool->Get().get();
}

bool ResourceManager::ShouldLoadInline() const {
    return !mThreadPool || IsOnExecutor() || Operation::HasCurrent();
}

bool ResourceManager::BeginFinalizationLocked() {
    if (mState->Phase != Lifecycle::Draining || mState->ActiveOperations != 0) {
        return false;
    }
    mState->Phase = Lifecycle::Finalizing;
    mState->ShutdownThread = std::this_thread::get_id();
    return true;
}

void ResourceManager::FinishOperation() {
    std::unique_lock lock(mState->Mutex);
    --mState->ActiveOperations;
    if (BeginFinalizationLocked()) {
        lock.unlock();
        FinishShutdown();
    }
}

void ResourceManager::FinishShutdown() {
    // Keep admission closed while destroying the entries. Their destructors can reenter
    // the manager, so hold neither the cache lock nor the lifecycle lock here.
    {
        Cache retired;
        {
            const std::lock_guard lock(mMutex);
            retired.swap(mResourceCache);
        }
    }
    {
        const std::lock_guard lock(mState->Mutex);
        mState->ShutdownThread = {};
        mState->Phase = Lifecycle::Closed;
        mState->Retired.notify_all();
    }
    StopDisposalLane(mState->Disposals);
}

bool ResourceManager::Shutdown() {
    // Clearing the cache can release a resource's last strong reference back to us.
    const auto owner = weak_from_this().lock();
    return ShutdownImpl(true);
}

ResourceManager::ContextShutdownBatch::ContextShutdownBatch(std::vector<std::shared_ptr<LifecycleState>> states)
    : mStates(std::move(states)), mArmed(true) {
}

ResourceManager::ContextShutdownBatch::ContextShutdownBatch(ContextShutdownBatch&& other) noexcept
    : mStates(std::move(other.mStates)), mArmed(std::exchange(other.mArmed, false)) {
}

ResourceManager::ContextShutdownBatch::~ContextShutdownBatch() {
    // Releasing an incomplete batch could let one manager finalize while later
    // managers remain open. Context teardown is fail-stop on that invariant.
    if (mArmed) {
        std::terminate();
    }
}

void ResourceManager::ContextShutdownBatch::Release() noexcept {
    if (!mArmed) {
        return;
    }
    for (const auto& state : mStates) {
        const std::lock_guard lock(state->Mutex);
        if (--state->DrainDeferrals == 0) {
            state->Retired.notify_all();
        }
    }
    mArmed = false;
}

ResourceManager::ContextShutdownBatch
ResourceManager::ClaimContextShutdown(const std::vector<std::shared_ptr<ResourceManager>>& managers) {
    std::vector<std::shared_ptr<LifecycleState>> states;
    states.reserve(managers.size());
    for (const auto& manager : managers) {
        states.push_back(manager->mState);
    }
    std::sort(states.begin(), states.end(), [](const auto& lhs, const auto& rhs) {
        return std::less<const LifecycleState*>{}(lhs.get(), rhs.get());
    });
    states.erase(std::unique(states.begin(), states.end()), states.end());

    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(states.size());
    for (const auto& state : states) {
        locks.emplace_back(state->Mutex);
    }

    for (const auto& manager : managers) {
        const auto& state = manager->mState;
        if (Operation::IsCurrent(*manager) || sCurrentDisposalLane == state->Disposals.get() ||
            (state->Phase == Lifecycle::Finalizing && state->ShutdownThread == std::this_thread::get_id())) {
            std::terminate();
        }
    }

    std::vector<std::shared_ptr<LifecycleState>> claimed;
    claimed.reserve(states.size());
    for (const auto& state : states) {
        if (state->Phase == Lifecycle::Open || state->Phase == Lifecycle::AdmissionClosed) {
            claimed.push_back(state);
        }
    }
    for (const auto& state : claimed) {
        ++state->DrainDeferrals;
    }
    return ContextShutdownBatch(std::move(claimed));
}

void ResourceManager::CloseForContext(const std::vector<std::shared_ptr<ResourceManager>>& managers) {
    auto batch = ClaimContextShutdown(managers);
    for (const auto& manager : managers) {
        manager->CloseAdmissionAndCancelQueued();
    }
    batch.Release();
}

void ResourceManager::CloseAdmissionAndCancelQueued() noexcept {
    const std::lock_guard lock(mState->Mutex);
    CloseAdmissionAndCancelQueuedLocked();
}

void ResourceManager::CloseAdmissionAndCancelQueuedLocked() noexcept {
    if (mState->Phase != Lifecycle::Open) {
        return;
    }
    mState->Phase = Lifecycle::AdmissionClosed;
    decltype(mState->PendingJobs) pending;
    pending.swap(mState->PendingJobs);
    // Complete every cancelled promise, then hand the already-allocated
    // payload nodes to this manager's lane. Enqueue performs no allocation,
    // and payload destruction never runs under either lifecycle or lane lock.
    // Finalization is deliberately a later phase: Context first closes every
    // directly owned manager so one manager cannot wait on another's queue.
    for (auto& [id, node] : pending) {
        node->Job(nullptr, {});
        EnqueueDisposalLocked(*mState, std::move(node));
    }
}

bool ResourceManager::ShutdownImpl(bool waitForLeaseOwners) {
    const bool canWait = !IsOnExecutor() && !Operation::IsCurrent(*this) && !Detail::IsOffPoolFinalizerThread();
    CloseAdmissionAndCancelQueued();
    std::unique_lock lock(mState->Mutex);
    const auto retired = [this, waitForLeaseOwners] {
        return mState->Phase == Lifecycle::Closed && (!waitForLeaseOwners || mState->LiveLeases == 0);
    };
    for (;;) {
        if (mState->Phase == Lifecycle::AdmissionClosed && mState->DrainDeferrals == 0) {
            mState->Phase = Lifecycle::Draining;
        }
        if (BeginFinalizationLocked()) {
            lock.unlock();
            FinishShutdown();
            lock.lock();
        }
        if (retired()) {
            return true;
        }
        if (!canWait || mState->ShutdownThread == std::this_thread::get_id()) {
            return false;
        }
        ++mState->ShutdownWaiters;
        mState->Retired.notify_all();
        mState->Retired.wait(lock, [&] {
            return retired() || (mState->Phase == Lifecycle::AdmissionClosed && mState->DrainDeferrals == 0);
        });
        --mState->ShutdownWaiters;
    }
}

bool ResourceManager::StartDisposalLane() {
    auto lane = mState->Disposals;
    try {
        std::call_once(lane->Start,
                       [lane] { Detail::RunOffPoolWorker([lane] { ResourceManager::RunDisposalLane(lane); }); });
    } catch (...) { return false; }
    return true;
}

void ResourceManager::RunDisposalLane(const std::shared_ptr<DisposalLane>& lane) {
    const auto* previous = std::exchange(sCurrentDisposalLane, lane.get());
    std::unique_lock lock(lane->Mutex);
    for (;;) {
        lane->Changed.wait(lock, [&] { return lane->Stopping || lane->Head != nullptr; });
        if (lane->Head == nullptr) {
            break;
        }
        auto* node = lane->Head;
        lane->Head = node->Next;
        if (lane->Head == nullptr) {
            lane->Tail = nullptr;
        }
        lock.unlock();
        node->Job = {};
        delete node;
        lock.lock();
        --lane->Pending;
        lane->Changed.notify_all();
    }
    sCurrentDisposalLane = previous;
}

void ResourceManager::EnqueueDisposalLocked(LifecycleState& state, std::unique_ptr<PendingJobNode> node) noexcept {
    auto lane = state.Disposals;
    auto* raw = node.release();
    raw->Next = nullptr;
    const std::lock_guard lock(lane->Mutex);
    if (lane->Tail != nullptr) {
        lane->Tail->Next = raw;
    } else {
        lane->Head = raw;
    }
    lane->Tail = raw;
    ++lane->Pending;
    lane->Changed.notify_one();
}

void ResourceManager::StopDisposalLane(const std::shared_ptr<DisposalLane>& lane) noexcept {
    const std::lock_guard lock(lane->Mutex);
    lane->Stopping = true;
    lane->Changed.notify_all();
}

bool ResourceManager::WaitForDeferredDisposals() {
    auto lane = mState->Disposals;
    if (sCurrentDisposalLane == lane.get()) {
        return false;
    }
    std::unique_lock lock(lane->Mutex);
    ++lane->Waiters;
    lane->Changed.notify_all();
    lane->Changed.wait(lock, [&] { return lane->Pending == 0; });
    --lane->Waiters;
    return true;
}

ResourceManager::QueueStub::~QueueStub() {
    auto state = State.lock();
    if (!state) {
        return;
    }
    std::unique_lock lock(state->Mutex);
    auto job = state->PendingJobs.extract(Id);
    if (job.empty()) {
        return;
    }
    // Publish cancellation before a concurrent Shutdown can observe the entry
    // missing. The null path only completes the promise. Capture destruction
    // can run caller code, so reserve its off-pool disposal before releasing
    // the lifecycle lock. Context's teardown fence must not miss this handoff.
    auto node = std::move(job.mapped());
    node->Job(nullptr, {});
    ResourceManager::EnqueueDisposalLocked(*state, std::move(node));
    lock.unlock();
}

bool ResourceManager::QueueJob(PendingJob& job, BS::priority_t priority) {
    auto owner = weak_from_this();
    auto executor = mThreadPool ? mThreadPool->Get() : nullptr;
    if (!executor || owner.expired()) {
        return false;
    }
    {
        const std::lock_guard lock(mState->Mutex);
        if (mState->Phase != Lifecycle::Open) {
            return false;
        }
    }
    auto node = std::make_unique<PendingJobNode>();
    if (!StartDisposalLane()) {
        return false;
    }
    auto stub = std::make_shared<QueueStub>();
    {
        const std::lock_guard lock(mState->Mutex);
        if (mState->Phase != Lifecycle::Open) {
            return false;
        }
        const auto id = mState->NextJobId++;
        auto [pending, inserted] = mState->PendingJobs.try_emplace(id);
        if (!inserted) {
            return false;
        }
        // All throwing map allocation and rehash work finished while the
        // caller still owned its payload. These ownership changes are
        // no-throw, and the newly inserted mapped value is known empty.
        pending->second = std::move(node);
        pending->second->Job.swap(job);
        stub->Id = id;
        stub->State = mState;
    }
    // Shutdown can cancel the registry entry while an insertion waits on BS.
    // If a resource callback owns an outer lease, hand off the insertion itself
    // so the callback can return while a purge destructor holds the BS mutex.
    auto submit = [executor = std::move(executor), owner, stub = std::move(stub), priority]() mutable {
        executor->detach_task(
            [stub = std::move(stub), owner] {
                if (auto state = stub->State.lock()) {
                    Operation operation(*state, owner, stub->Id);
                    if (operation) {
                        operation.Run();
                    }
                }
            },
            priority);
    };
    if (Operation::HasCurrent()) {
        mThreadPool->SubmitOffPool(std::move(submit));
    } else {
        submit();
    }
    return true;
}

template <typename Work> auto ResourceManager::Submit(Work work, BS::priority_t priority) {
    using Result = std::invoke_result_t<Work, ResourceManager&, const Dependencies&>;
    auto promise = std::make_shared<std::promise<Result>>();
    auto future = promise->get_future().share();
    PendingJob job = [promise, work = std::move(work)](ResourceManager* manager, const Dependencies& deps) {
        try {
            if constexpr (std::is_void_v<Result>) {
                if (manager) {
                    work(*manager, deps);
                }
                promise->set_value();
            } else {
                promise->set_value(manager ? work(*manager, deps) : Result{});
            }
        } catch (...) { promise->set_exception(std::current_exception()); }
    };
    if (!QueueJob(job, priority)) {
        job(nullptr, {});
    }
    return future;
}

void ResourceManager::OnInit(const nlohmann::json& initArgs) {
    Operation operation(*this);
    if (!operation) {
        throw std::runtime_error("Cannot initialize a retired ResourceManager");
    }
    auto archivePaths = initArgs.value("archivePaths", std::vector<std::string>{});
    auto hashesVec = initArgs.value("validHashes", std::vector<uint32_t>{});
    std::unordered_set<uint32_t> validHashes(hashesVec.begin(), hashesVec.end());

    auto archives = std::make_shared<ArchiveManager>(nullptr, mKeystore);
    auto loader = std::shared_ptr<ResourceLoader>(new ResourceLoader(std::weak_ptr<ArchiveManager>(archives)));
    archives->Init(archivePaths, validHashes);
    if (!archives->IsInitialized()) {
        throw std::runtime_error("Failed to initialize ArchiveManager");
    }

    const std::lock_guard lock(mState->Mutex);
    mDependencies = { std::move(archives), std::move(loader) };
}

ResourceManager::~ResourceManager() {
    // A lease releasing the last owner may enter this destructor. Its work and
    // dependencies have already retired, so do not wait for that lease's return.
    ShutdownImpl(false);
    // Guard against logging after the Logger component (and spdlog) has shut down
    // during Context teardown.
    if (auto logger = spdlog::default_logger()) {
        SPDLOG_LOGGER_INFO(logger, "destruct ResourceManager");
    }
}

std::shared_ptr<File> ResourceManager::LoadFileProcess(const std::string& filePath) {
    return LoadFileProcess(ResourceIdentifier(filePath, mDefaultCacheOwner, mDefaultCacheArchive));
}

std::shared_ptr<File> ResourceManager::LoadFileProcess(uint64_t hash) {
    return LoadFileProcess(ResourceIdentifier(hash, mDefaultCacheOwner, mDefaultCacheArchive));
}

std::shared_ptr<File> ResourceManager::LoadFileProcess(const ResourceIdentifier& identifier) {
    Operation operation(*this);
    return operation ? LoadFile(operation.Deps, identifier) : nullptr;
}

std::shared_ptr<File> ResourceManager::LoadFile(const Dependencies& deps, const ResourceIdentifier& identifier) {
    auto archive = identifier.GetParent();
    std::shared_ptr<File> file;
    if (archive) {
        file =
            identifier.IsPath() ? archive->LoadFile(identifier.GetPath()) : archive->LoadFile(identifier.GetPathHash());
    } else if (deps.Archives) {
        file = identifier.IsPath() ? deps.Archives->LoadFile(identifier.GetPath())
                                   : deps.Archives->LoadFile(identifier.GetPathHash());
    }

    if (file != nullptr) {
        if (identifier.IsPath()) {
            SPDLOG_TRACE("Loaded File {} on ResourceManager", identifier.GetPath());
        } else {
            SPDLOG_TRACE("Loaded File {} on ResourceManager", identifier.GetPathHash());
        }
    } else {
        if (identifier.IsPath()) {
            SPDLOG_TRACE("Could not load File {} in ResourceManager", identifier.GetPath());
        } else {
            SPDLOG_TRACE("Could not load File {} in ResourceManager", identifier.GetPathHash());
        }
    }
    return file;
}

std::shared_ptr<ResourceInitData> ResourceManager::ResolveMetaAlias(const ResourceIdentifier& identifier) {
    Operation operation(*this);
    return operation ? ResolveMetaAlias(operation.Deps, identifier) : nullptr;
}

std::shared_ptr<ResourceInitData> ResourceManager::ResolveMetaAlias(const Dependencies& deps,
                                                                    const ResourceIdentifier& identifier) {
    if (!deps.Archives || !deps.Loader) {
        return nullptr;
    }
    const std::string* basePath =
        identifier.IsPath() ? &identifier.GetPath() : deps.Archives->HashToString(identifier.GetPathHash());
    if (basePath == nullptr || basePath->empty()) {
        return nullptr;
    }

    auto metaFile = LoadFile(deps, { *basePath + ".meta", identifier.GetOwner(), identifier.GetParent() });
    if (metaFile == nullptr) {
        return nullptr;
    }

    auto metaInitData = deps.Loader->ReadResourceInitData(*basePath, metaFile);

    auto targetIdentifier = metaInitData->Identifier;
    targetIdentifier.SetOwner(identifier.GetOwner());
    metaInitData->Identifier = targetIdentifier;

    // Both candidates are ranked by the archive holding them, and the higher one loads. A tie
    // means one archive supplies both, and there its `.meta` is the more specific instruction.
    // Nothing at the requested path reports -1, so any reachable target outranks it.
    const int32_t targetPriority = deps.Archives->GetFilePriority(targetIdentifier);
    const int32_t basePriority = deps.Archives->GetFilePriority(identifier);
    if (targetPriority < basePriority) {
        SPDLOG_TRACE("Alias {} -> {} not taken: target ranks {} against {} at the requested path", *basePath,
                     targetIdentifier.GetPath(), targetPriority, basePriority);
        return nullptr;
    }

    return metaInitData;
}

ResourceManager::PendingLoad::PendingLoad(ResourceManager& manager, const ResourceIdentifier& identifier)
    : mManager(manager), mIdentifier(identifier) {
    const std::lock_guard<std::mutex> lock(mManager.mMutex);
    auto& state = mManager.mPendingLoads[mIdentifier];
    ++state.active;
    mGeneration = state.generation;
}

ResourceManager::PendingLoad::~PendingLoad() {
    const std::lock_guard<std::mutex> lock(mManager.mMutex);
    auto state = mManager.mPendingLoads.find(mIdentifier);
    if (--state->second.active == 0) {
        mManager.mPendingLoads.erase(state);
    }
}

// The caller holds the cache mutex, so invalidation and the cache change are atomic.
void ResourceManager::InvalidatePendingLoad(const ResourceIdentifier& identifier) {
    if (auto it = mPendingLoads.find(identifier); it != mPendingLoads.end()) {
        ++it->second.generation;
    }
}

std::shared_ptr<IResource> ResourceManager::PublishResource(const PendingLoad& pending,
                                                            std::shared_ptr<IResource> resource) {
    const auto& identifier = pending.Identifier();
    CacheEntry displaced = ResourceLoadError::NotCached;
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        const auto current = mResourceCache.find(identifier);
        if (current != mResourceCache.end()) {
            if (auto winner = GetCachedResource(current->second)) {
                return winner;
            }
        }
        if (pending.Generation() != mPendingLoads.at(identifier).generation) {
            return nullptr;
        }

        // Move the old entry out before replacement. Its destructor may re-enter the cache.
        auto& entry = mResourceCache[identifier];
        displaced = std::move(entry);
        entry = resource ? CacheEntry(resource) : CacheEntry(ResourceLoadError::NotFound);
    }
    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceProcess(const ResourceIdentifier& identifier, bool loadExact,
                                                                std::shared_ptr<ResourceInitData> initData) {
    Operation operation(*this);
    return operation ? LoadResourceImpl(operation.Deps, identifier, loadExact, std::move(initData)) : nullptr;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceImpl(const Dependencies& deps,
                                                             const ResourceIdentifier& identifier, bool loadExact,
                                                             std::shared_ptr<ResourceInitData> initData) {
    if (initData != nullptr) {
        initData->Identifier = identifier;
    }

    // Check for and remove the OTR signature
    if (identifier.IsPath() && OtrSignatureCheck(identifier.GetPath().c_str())) {
        const auto newFilePath = identifier.GetPath().substr(7);
        return LoadResourceImpl(deps, { newFilePath, identifier.GetOwner(), identifier.GetParent() }, false, initData);
    }

    // Cache the starts_with check to avoid repeated string comparisons
    const bool isAltPath = identifier.IsPath() && identifier.GetPath().starts_with(IResource::gAltAssetPrefix);
    const bool shouldCheckAlt = identifier.IsPath() && !loadExact && mAltAssetsEnabled && !isAltPath;

    // Attempt to load the alternate version of the asset, if we fail then we continue trying to load the standard
    // asset.
    if (shouldCheckAlt) {
        std::string altPath = IResource::gAltAssetPrefix;
        altPath += identifier.GetPath();
        auto altResource = LoadResourceImpl(deps, { std::move(altPath), identifier.GetOwner(), identifier.GetParent() },
                                            loadExact, initData);

        if (altResource != nullptr) {
            return altResource;
        }
    }

    // While waiting in the queue, another thread could have loaded the resource.
    // In a last attempt to avoid doing work that will be discarded, let's check if the cached version exists.
    auto cacheLine = CheckCache(identifier, loadExact);
    auto cachedResource = GetCachedResource(cacheLine);
    if (cachedResource != nullptr) {
        return cachedResource;
    }

    // Check for resource load errors which can indicate an alternate asset.
    // If we are attempting to load an alternate asset, we can return null
    if (!loadExact && mAltAssetsEnabled && isAltPath) {
        if (std::holds_alternative<ResourceLoadError>(cacheLine)) {
            try {
                // If we have attempted to cache an alternate asset, but failed, we return nullptr and rely on the
                // calling function to return a regular asset. If we have NOT attempted load already, attempt the load.
                auto loadError = std::get<ResourceLoadError>(cacheLine);
                if (loadError != ResourceLoadError::NotCached) {
                    return nullptr;
                }
            } catch (std::bad_variant_access const& e) {
                // This should never happen. The holds_alternative check above should prevent it.
                SPDLOG_ERROR("Unexpected bad_variant_access in LoadResourceProcess: {}", e.what());
            }
        }
    }

    if (!deps.Loader) {
        return nullptr;
    }

    const PendingLoad pending(*this, identifier);
    const auto& key = pending.Identifier();

    // A `.meta` beside this path can name a different file to load in its place
    std::shared_ptr<File> file = nullptr;
    if (initData == nullptr) {
        if (auto metaInitData = ResolveMetaAlias(deps, key)) {
            file = LoadFile(deps, metaInitData->Identifier);
            if (file != nullptr) {
                initData = metaInitData;
            }
        }
    }

    // Get the file from the OTR
    if (file == nullptr) {
        file = LoadFile(deps, key);
    }

    if (file == nullptr) {
        if (key.IsPath()) {
            SPDLOG_TRACE("Failed to load resource file at path {}", key.GetPath());
        } else {
            SPDLOG_TRACE("Failed to load resource file at hash {}", key.GetPathHash());
        }
        return PublishResource(pending, nullptr);
    }

    auto resource = PublishResource(pending, deps.Loader->LoadResource(key, file, initData));

    if (resource != nullptr) {
        if (key.IsPath()) {
            SPDLOG_TRACE("Loaded Resource {} on ResourceManager", key.GetPath());
        } else {
            SPDLOG_TRACE("Loaded Resource {} on ResourceManager", key.GetPathHash());
        }
    } else {
        if (key.IsPath()) {
            SPDLOG_TRACE("Resource load FAILED {} on ResourceManager", key.GetPath());
        } else {
            SPDLOG_TRACE("Resource load FAILED {} on ResourceManager", key.GetPathHash());
        }
    }

    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceProcess(const std::string& filePath, bool loadExact,
                                                                std::shared_ptr<ResourceInitData> initData) {
    return LoadResourceProcess({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, std::move(initData));
}

std::shared_future<std::shared_ptr<IResource>>
ResourceManager::LoadResourceAsync(const ResourceIdentifier& identifier, bool loadExact, BS::priority_t priority,
                                   std::shared_ptr<ResourceInitData> initData) {
    auto request = NormalizeLoadRequest(identifier, initData);
    {
        Operation operation(*this);
        if (!operation) {
            return ReadyFuture<std::shared_ptr<IResource>>();
        }
        if (auto cached = GetCachedResource(CheckCache(request, loadExact))) {
            return ReadyFuture(std::move(cached));
        }
    }
    return Submit(
        [request = std::move(request), loadExact, initData = std::move(initData)](ResourceManager& manager,
                                                                                  const Dependencies& deps) {
            return manager.LoadResourceImpl(deps, request, loadExact, initData);
        },
        priority);
}

std::shared_future<std::shared_ptr<IResource>>
ResourceManager::LoadResourceAsync(const std::string& filePath, bool loadExact, BS::priority_t priority,
                                   std::shared_ptr<ResourceInitData> initData) {
    return LoadResourceAsync({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, priority,
                             std::move(initData));
}

std::shared_ptr<IResource> ResourceManager::LoadResource(const ResourceIdentifier& identifier, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
    if (!ShouldLoadInline()) {
        return LoadResourceAsync(identifier, loadExact, BS::pr::highest, std::move(initData)).get();
    }
    Operation operation(*this);
    return operation ? LoadResourceInline(operation.Deps, identifier, loadExact, std::move(initData)) : nullptr;
}

std::shared_ptr<IResource> ResourceManager::LoadResourceInline(const Dependencies& deps,
                                                               const ResourceIdentifier& identifier, bool loadExact,
                                                               std::shared_ptr<ResourceInitData> initData) {
    auto request = NormalizeLoadRequest(identifier, initData);
    auto resource = GetCachedResource(CheckCache(request, loadExact));
    if (!resource) {
        resource = LoadResourceImpl(deps, request, loadExact, std::move(initData));
    }
    if (resource == nullptr) {
        if (identifier.IsPath()) {
            SPDLOG_TRACE("Failed to load resource file at path {}", identifier.GetPath());
        } else {
            SPDLOG_TRACE("Failed to load resource file at hash {}", identifier.GetPathHash());
        }
    }
    return resource;
}

std::shared_ptr<IResource> ResourceManager::LoadResource(const std::string& filePath, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
    return LoadResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, std::move(initData));
}

std::shared_ptr<IResource> ResourceManager::LoadResource(uint64_t crc, bool loadExact,
                                                         std::shared_ptr<ResourceInitData> initData) {
    return LoadResource({ crc, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact, std::move(initData));
}

std::variant<ResourceManager::ResourceLoadError, std::shared_ptr<IResource>>
ResourceManager::CheckCache(const ResourceIdentifier& identifier, bool loadExact) {
    if (!loadExact && mAltAssetsEnabled && identifier.IsPath() &&
        !identifier.GetPath().starts_with(IResource::gAltAssetPrefix)) {
        const auto altPath = IResource::gAltAssetPrefix + identifier.GetPath();
        auto altCacheResult = CheckCache({ altPath, identifier.GetOwner(), identifier.GetParent() }, loadExact);

        // If the type held at this cache index is a resource, then we return it.
        // Else we attempt to load standard definition assets.
        if (std::holds_alternative<std::shared_ptr<IResource>>(altCacheResult)) {
            return altCacheResult;
        }
    }

    const std::lock_guard<std::mutex> lock(mMutex);

    auto cacheFind = mResourceCache.find(identifier);
    if (cacheFind == mResourceCache.end()) {
        return ResourceLoadError::NotCached;
    }

    return cacheFind->second;
}

std::variant<ResourceManager::ResourceLoadError, std::shared_ptr<IResource>>
ResourceManager::CheckCache(const std::string& filePath, bool loadExact) {
    return CheckCache({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact);
}

std::shared_ptr<IResource> ResourceManager::GetCachedResource(const ResourceIdentifier& identifier, bool loadExact) {
    Operation operation(*this);
    return operation ? GetCachedResource(CheckCache(identifier, loadExact)) : nullptr;
}

std::shared_ptr<IResource> ResourceManager::GetCachedResource(const std::string& filePath, bool loadExact) {
    // Gets the cached resource based on filePath.
    return GetCachedResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, loadExact);
}

std::shared_ptr<IResource>
ResourceManager::GetCachedResource(std::variant<ResourceLoadError, std::shared_ptr<IResource>> cacheLine) {
    // Gets the cached resource based on a cache line std::variant from the cache map.
    if (std::holds_alternative<std::shared_ptr<IResource>>(cacheLine)) {
        try {
            auto resource = std::get<std::shared_ptr<IResource>>(cacheLine);

            if (resource.use_count() <= 0) {
                return nullptr;
            }

            if (resource->IsDirty()) {
                return nullptr;
            }

            return resource;
        } catch (std::bad_variant_access const& e) {
            // This should never happen. The holds_alternative check above should prevent it.
            SPDLOG_ERROR("Unexpected bad_variant_access in GetCachedResource: {}", e.what());
        }
    }

    return nullptr;
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>>
ResourceManager::LoadResourcesProcess(const ResourceFilter& filter) {
    Operation operation(*this);
    return operation ? LoadResourcesImpl(operation.Deps, filter) : nullptr;
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>>
ResourceManager::LoadResourcesImpl(const Dependencies& deps, const ResourceFilter& filter) {
    if (!deps.Archives) {
        return nullptr;
    }
    auto loadedList = std::make_shared<std::vector<std::shared_ptr<IResource>>>();
    auto fileList = deps.Archives->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);
    loadedList->reserve(fileList->size());

    for (const auto& fileName : *fileList) {
        std::shared_ptr<ResourceInitData> initData;
        auto identifier = NormalizeLoadRequest({ fileName, filter.Owner, filter.Parent }, initData);

        // This may already be executing on the only worker of the pool.
        auto resource = GetCachedResource(CheckCache(identifier));
        if (!resource) {
            resource = LoadResourceImpl(deps, identifier, false, nullptr);
        }
        loadedList->push_back(std::move(resource));
    }

    return loadedList;
}

std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
ResourceManager::LoadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority) {
    return Submit([filter](ResourceManager& manager,
                           const Dependencies& deps) { return manager.LoadResourcesImpl(deps, filter); },
                  priority);
}

std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
ResourceManager::LoadResourcesAsync(const std::string& searchMask, BS::priority_t priority) {
    return LoadResourcesAsync({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive }, priority);
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>> ResourceManager::LoadResources(const std::string& searchMask) {
    return LoadResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

std::shared_ptr<std::vector<std::shared_ptr<IResource>>> ResourceManager::LoadResources(const ResourceFilter& filter) {
    if (!ShouldLoadInline()) {
        return LoadResourcesAsync(filter, BS::pr::highest).get();
    }
    return LoadResourcesProcess(filter);
}

void ResourceManager::DirtyResources(const ResourceFilter& filter) {
    Submit(
        [filter](ResourceManager& manager, const Dependencies& deps) {
            if (!deps.Archives) {
                return;
            }
            auto list = deps.Archives->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);
            for (const auto& key : *list) {
                const ResourceIdentifier identifier{ key, filter.Owner, filter.Parent };
                auto resource = manager.GetCachedResource(manager.CheckCache(identifier));
                if (resource) {
                    resource->Dirty();
                } else {
                    manager.EraseCacheEntry(identifier);
                }
            }
        },
        BS::pr::normal);
}

void ResourceManager::DirtyResources(const std::string& searchMask) {
    DirtyResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

void ResourceManager::UnloadResourcesAsync(const std::string& searchMask, BS::priority_t priority) {
    UnloadResourcesAsync({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive }, priority);
}

void ResourceManager::UnloadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority) {
    Submit([filter](ResourceManager& manager, const Dependencies& deps) { manager.UnloadResourcesImpl(deps, filter); },
           priority);
}

void ResourceManager::UnloadResources(const std::string& searchMask) {
    UnloadResources({ { searchMask }, {}, mDefaultCacheOwner, mDefaultCacheArchive });
}

void ResourceManager::UnloadResources(const ResourceFilter& filter) {
    UnloadResourcesProcess(filter);
}

void ResourceManager::UnloadResourcesProcess(const ResourceFilter& filter) {
    Operation operation(*this);
    if (operation) {
        UnloadResourcesImpl(operation.Deps, filter);
    }
}

void ResourceManager::UnloadResourcesImpl(const Dependencies& deps, const ResourceFilter& filter) {
    if (deps.Archives) {
        auto list = deps.Archives->ListFiles(filter.IncludeMasks, filter.ExcludeMasks);
        for (const auto& key : *list) {
            EraseCacheEntry({ key, mDefaultCacheOwner, mDefaultCacheArchive });
        }
    }
}

std::shared_ptr<ArchiveManager> ResourceManager::GetArchiveManager() {
    const std::lock_guard lock(mState->Mutex);
    return mDependencies.Archives;
}

std::shared_ptr<ResourceLoader> ResourceManager::GetResourceLoader() {
    const std::lock_guard lock(mState->Mutex);
    return mDependencies.Loader;
}

size_t ResourceManager::EraseCacheEntry(const ResourceIdentifier& identifier) {
    Cache::node_type retired;
    {
        const std::lock_guard lock(mMutex);
        InvalidatePendingLoad(identifier);
        retired = mResourceCache.extract(identifier);
    }
    return retired.empty() ? 0 : 1;
}

void ResourceManager::ReplaceCacheEntry(const ResourceIdentifier& identifier, CacheEntry value) {
    // The value replaced in the map is destroyed after the lock guard unwinds.
    const std::lock_guard lock(mMutex);
    InvalidatePendingLoad(identifier);
    std::swap(mResourceCache[identifier], value);
}

size_t ResourceManager::UnloadResource(const ResourceIdentifier& identifier) {
    Operation operation(*this);
    return operation ? EraseCacheEntry(identifier) : 0;
}

size_t ResourceManager::UnloadResource(const std::string& filePath) {
    return UnloadResource({ filePath, mDefaultCacheOwner, mDefaultCacheArchive });
}

void ResourceManager::CacheExternalResource(const std::string& filePath, std::shared_ptr<IResource> resource) {
    Operation operation(*this);
    if (operation) {
        ReplaceCacheEntry({ filePath, mDefaultCacheOwner, mDefaultCacheArchive }, std::move(resource));
    }
}

bool ResourceManager::WriteResource(const ResourceIdentifier& identifier, const std::vector<uint8_t>& data,
                                    bool unloadFile) {
    Operation operation(*this);
    return operation && WriteResourceImpl(operation.Deps, identifier, data, unloadFile);
}

bool ResourceManager::WriteResourceImpl(const Dependencies& deps, const ResourceIdentifier& identifier,
                                        const std::vector<uint8_t>& data, bool unloadFile) {
    if (!deps.Archives) {
        return false;
    }
    std::string path;
    if (identifier.IsPath()) {
        path = identifier.GetPath();
    } else {
        const std::string* resolvedPath = deps.Archives->HashToString(identifier.GetPathHash());
        if (resolvedPath == nullptr) {
            return false;
        }
        path = *resolvedPath;
    }

    std::shared_ptr<Archive> archive = identifier.GetParent();

    if (!archive) {
        archive = deps.Archives->GetArchiveFromFile(path);
    }

    if (!archive) {
        return false;
    }

    if (!deps.Archives->WriteFile(archive, path, data)) {
        return false;
    }

    if (unloadFile) {
        EraseCacheEntry(identifier);
    }

    return true;
}

bool ResourceManager::WriteResource(uint64_t hash, const std::vector<uint8_t>& data, bool unloadFile) {
    Operation operation(*this);
    if (!operation || !operation.Deps.Archives) {
        return false;
    }
    const auto& deps = operation.Deps;
    const std::string* resolvedPath = deps.Archives->HashToString(hash);
    if (resolvedPath == nullptr) {
        return false;
    }

    ResourceIdentifier identifier(hash, mDefaultCacheOwner, mDefaultCacheArchive);

    auto archive = deps.Archives->GetArchiveFromFile(*resolvedPath);
    if (archive == nullptr) {
        return false;
    }

    identifier.SetParent(archive);
    return WriteResourceImpl(deps, identifier, data, unloadFile);
}

bool ResourceManager::OtrSignatureCheck(const char* fileName) {
    return HasOtrSignature(fileName);
}

bool ResourceManager::IsAltAssetsEnabled() {
    return mAltAssetsEnabled;
}

void ResourceManager::SetAltAssetsEnabled(bool isEnabled) {
    Operation operation(*this);
    if (operation) {
        mAltAssetsEnabled = isEnabled;
    }
}

template <typename Result>
Result ResourceManager::ReadResource(const ResourceIdentifier& identifier, Result (IResource::*read)()) {
    const bool loadInline = ShouldLoadInline();
    // An off-pool load is cancellable until claimed. Acquire the accessor's lease
    // after any queue wait so shutdown can finish even if the executor is purging.
    auto loadedOffPool = loadInline ? nullptr : LoadResource(identifier);
    Operation operation(*this);
    if (!operation) {
        return Result{};
    }
    auto resource = loadInline ? LoadResourceInline(operation.Deps, identifier) : std::move(loadedOffPool);
    return resource ? ((*resource).*read)() : Result{};
}

size_t ResourceManager::GetResourceSize(std::shared_ptr<IResource> resource) {
    Operation operation(*this);
    return operation && resource ? resource->GetPointerSize() : 0;
}

size_t ResourceManager::GetResourceSize(const char* name) {
    return ReadResource({ name, mDefaultCacheOwner, mDefaultCacheArchive }, &IResource::GetPointerSize);
}

size_t ResourceManager::GetResourceSize(uint64_t crc) {
    return ReadResource({ crc, mDefaultCacheOwner, mDefaultCacheArchive }, &IResource::GetPointerSize);
}

bool ResourceManager::GetResourceIsCustom(std::shared_ptr<IResource> resource) {
    if (resource == nullptr) {
        return false;
    }

    return resource->GetInitData()->IsCustom;
}

bool ResourceManager::GetResourceIsCustom(const char* name) {
    auto resource = LoadResource(name);

    return GetResourceIsCustom(resource);
}

bool ResourceManager::GetResourceIsCustom(uint64_t crc) {
    auto resource = LoadResource(crc);

    return GetResourceIsCustom(resource);
}

void* ResourceManager::GetResourceRawPointer(std::shared_ptr<IResource> resource) {
    Operation operation(*this);
    return operation && resource ? resource->GetRawPointer() : nullptr;
}

void* ResourceManager::GetResourceRawPointer(const char* name) {
    return ReadResource({ name, mDefaultCacheOwner, mDefaultCacheArchive }, &IResource::GetRawPointer);
}

void* ResourceManager::GetResourceRawPointer(uint64_t crc) {
    return ReadResource({ crc, mDefaultCacheOwner, mDefaultCacheArchive }, &IResource::GetRawPointer);
}

} // namespace Ship
