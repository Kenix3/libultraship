#pragma once

#include <unordered_map>
#include <unordered_set>
#include <string>
#include <list>
#include <vector>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <variant>
#include "ship/resource/ResourceIdentifier.h"
#include "ship/resource/Resource.h"
#include "ship/resource/ResourceLoader.h"
#include "ship/resource/archive/Archive.h"
#include "ship/resource/archive/ArchiveManager.h"
#include "ship/core/Component.h"
#include "ship/thread/ThreadPool.h"

#define BS_THREAD_POOL_ENABLE_PRIORITY
#define BS_THREAD_POOL_ENABLE_PAUSE
#include <BS_thread_pool.hpp>

namespace Ship {
struct File;
class Keystore;

/**
 * @brief Specifies which resources to include or exclude when performing a bulk load/unload.
 *
 * IncludeMasks and ExcludeMasks are glob-style patterns matched against resource paths.
 * Owner and Parent scope the query to resources loaded by a specific owner or from a
 * specific archive (pass 0 / nullptr to match all).
 */
struct ResourceFilter {
    ResourceFilter(const std::list<std::string>& includeMasks, const std::list<std::string>& excludeMasks,
                   const uintptr_t owner, const std::shared_ptr<Archive> parent);

    /** @brief Glob patterns that a resource path must match to be included. */
    const std::list<std::string> IncludeMasks;
    /** @brief Glob patterns that cause a matching resource to be excluded even when it matches IncludeMasks. */
    const std::list<std::string> ExcludeMasks;
    /** @brief Opaque owner handle; 0 matches resources from any owner. */
    const uintptr_t Owner = 0;
    /** @brief Archive to scope the query to; nullptr matches resources from any archive. */
    const std::shared_ptr<Archive> Parent = nullptr;
};

/**
 * @brief Central manager for loading, caching, and unloading game resources.
 *
 * ResourceManager sits between the game code and the archive/file system. It maintains
 * an in-memory cache of loaded IResource objects, dispatches asynchronous load requests
 * to a thread pool, and delegates actual deserialization to ResourceLoader.
 *
 * **Required dependencies (constructor-injected):**
 * - **ThreadPool** — used for all asynchronous resource load/unload operations.
 * - **Keystore** — optional; passed through to ArchiveManager/Archive for signature validation.
 *
 * Obtain the instance from `Context::GetChildren().GetFirst<ResourceManager>()`.
 */
class ResourceManager : public Component {
    typedef enum class ResourceLoadError { None, NotCached, NotFound } ResourceLoadError;

  public:
    explicit ResourceManager(std::shared_ptr<ThreadPool> threadPool = nullptr,
                             std::shared_ptr<Keystore> keystore = nullptr);
    ~ResourceManager() override;

    /**
     * @brief Closes admission, cancels queued resource work, and retires active operations.
     * Abandoned futures are settled during cancellation. Abandoned input is released off the pool lock.
     * @return true once resource retirement is complete. Calls on the executor or from within an active
     *         operation may return false while retirement continues. An off-executor owner can
     *         call again to wait before tearing down components used by resource work.
     */
    bool Shutdown();

    /** @brief Returns the ArchiveManager that manages the mounted archives. */
    std::shared_ptr<ArchiveManager> GetArchiveManager();
    /** @brief Returns the ResourceLoader responsible for deserializing file data. */
    std::shared_ptr<ResourceLoader> GetResourceLoader();

    /**
     * @brief Returns a resource from the cache if present, without loading from disk.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution and uses the exact path.
     * @return Cached IResource, or nullptr if not found in the cache.
     */
    std::shared_ptr<IResource> GetCachedResource(const std::string& filePath, bool loadExact = false);

    /**
     * @brief Returns a resource from the cache using a ResourceIdentifier.
     * @param identifier Exact resource identifier including owner and parent archive.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @return Cached IResource, or nullptr if not found.
     */
    std::shared_ptr<IResource> GetCachedResource(const ResourceIdentifier& identifier, bool loadExact = false);

    /**
     * @brief Loads a resource synchronously, returning it from the cache if already loaded.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides; pass nullptr to use defaults from the file header.
     * @return Loaded (or cached) IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResource(const std::string& filePath, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously, cast to the concrete type T.
     * @tparam T        Concrete resource type (must derive from IResource).
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Loaded (or cached) resource cast to T, or nullptr on failure.
     */
    template <typename T>
    std::shared_ptr<T> LoadResource(const std::string& filePath, bool loadExact = false,
                                    std::shared_ptr<ResourceInitData> initData = nullptr) {
        return std::static_pointer_cast<T>(LoadResource(filePath, loadExact, std::move(initData)));
    }

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier.
     * @param identifier Exact identifier (path/hash + owner + parent archive).
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Loaded (or cached) IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResource(const ResourceIdentifier& identifier, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier, cast to the concrete type T.
     * @tparam T         Concrete resource type (must derive from IResource).
     * @param identifier Exact identifier (path/hash + owner + parent archive).
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Loaded (or cached) resource cast to T, or nullptr on failure.
     */
    template <typename T>
    std::shared_ptr<T> LoadResource(const ResourceIdentifier& identifier, bool loadExact = false,
                                    std::shared_ptr<ResourceInitData> initData = nullptr) {
        return std::static_pointer_cast<T>(LoadResource(identifier, loadExact, std::move(initData)));
    }

    /**
     * @brief Loads a resource synchronously by content-hash CRC.
     * @param crc       64-bit content hash identifying the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Loaded IResource, or nullptr if the CRC is not found in any mounted archive.
     */
    std::shared_ptr<IResource> LoadResource(uint64_t crc, bool loadExact = false,
                                            std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously, bypassing the cache.
     *
     * Unlike LoadResource(), this always reads from the archive even if a cached copy exists.
     *
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param initData  Optional metadata overrides.
     * @return Freshly loaded IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResourceProcess(const std::string& filePath, bool loadExact = false,
                                                   std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Loads a resource synchronously by ResourceIdentifier, bypassing the cache.
     * @param identifier Exact identifier.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param initData   Optional metadata overrides.
     * @return Freshly loaded IResource, or nullptr on failure.
     */
    std::shared_ptr<IResource> LoadResourceProcess(const ResourceIdentifier& identifier, bool loadExact = false,
                                                   std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Schedules an asynchronous resource load and returns a future.
     * @param filePath  Virtual path of the resource.
     * @param loadExact If true, skips alt-asset path resolution.
     * @param priority  Thread-pool scheduling priority.
     * @param initData  Optional metadata overrides.
     * @return Shared future that will resolve to the loaded IResource (or nullptr on failure).
     */
    std::shared_future<std::shared_ptr<IResource>>
    LoadResourceAsync(const std::string& filePath, bool loadExact = false, BS::priority_t priority = BS::pr::normal,
                      std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Schedules an asynchronous resource load by ResourceIdentifier.
     * @param identifier Exact identifier.
     * @param loadExact  If true, skips alt-asset path resolution.
     * @param priority   Thread-pool scheduling priority.
     * @param initData   Optional metadata overrides.
     * @return Shared future that will resolve to the loaded IResource (or nullptr on failure).
     */
    std::shared_future<std::shared_ptr<IResource>>
    LoadResourceAsync(const ResourceIdentifier& identifier, bool loadExact = false,
                      BS::priority_t priority = BS::pr::normal, std::shared_ptr<ResourceInitData> initData = nullptr);

    /**
     * @brief Removes a resource from the cache by ResourceIdentifier.
     * @param identifier Identifier of the resource to evict.
     * @return Number of cache entries removed (0 or 1).
     */
    size_t UnloadResource(const ResourceIdentifier& identifier);

    /**
     * @brief Removes a resource from the cache by path.
     * @param filePath Virtual path of the resource to evict.
     * @return Number of cache entries removed (0 or 1).
     */
    size_t UnloadResource(const std::string& filePath);

    /**
     * @brief Inserts a runtime-built resource into the cache so LoadResource[Process] returns it by
     *        path, without any backing archive file. Used for textures synthesized at runtime.
     *        Evict with UnloadResource(filePath).
     * @param filePath Virtual path the resource will be retrievable under.
     * @param resource The resource to cache.
     */
    void CacheExternalResource(const std::string& filePath, std::shared_ptr<IResource> resource);

    /**
     * @brief Writes raw data into an archive and optionally evicts the stale cache entry.
     * @param identifier Identifier of the resource to write.
     * @param data       Raw bytes to write.
     * @param unloadFile If true, removes the old cache entry after writing.
     * @return true on success.
     */
    bool WriteResource(const ResourceIdentifier& identifier, const std::vector<uint8_t>& data, bool unloadFile);

    /**
     * @brief Writes raw data into an archive by hash and optionally evicts the stale cache entry.
     * @param hash       Virtual-file hash of the resource to write.
     * @param data       Raw bytes to write.
     * @param unloadFile If true, removes the old cache entry after writing.
     * @return true on success.
     */
    bool WriteResource(uint64_t hash, const std::vector<uint8_t>& data, bool unloadFile);

    /**
     * @brief Loads all resources whose paths match the given glob mask.
     * @param searchMask Glob pattern (e.g. @c "textures/ui/\*" ).
     * @return Pointer to a vector of loaded IResource objects.
     */
    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResources(const std::string& searchMask);

    /**
     * @brief Loads all resources matching the given filter.
     * @param filter ResourceFilter specifying include/exclude masks, owner, and parent archive.
     * @return Pointer to a vector of loaded IResource objects.
     */
    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResources(const ResourceFilter& filter);

    /**
     * @brief Asynchronously loads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     * @param priority   Thread-pool scheduling priority.
     * @return Shared future resolving to a vector of loaded IResource objects.
     */
    std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
    LoadResourcesAsync(const std::string& searchMask, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Asynchronously loads all resources matching a filter.
     * @param filter   ResourceFilter.
     * @param priority Thread-pool scheduling priority.
     * @return Shared future resolving to a vector of loaded IResource objects.
     */
    std::shared_future<std::shared_ptr<std::vector<std::shared_ptr<IResource>>>>
    LoadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Marks as dirty all cached resources whose paths match a glob mask.
     *
     * Dirty resources remain in the cache but are flagged for reload on next access.
     *
     * @param searchMask Glob pattern.
     */
    void DirtyResources(const std::string& searchMask);

    /**
     * @brief Marks as dirty all cached resources matching a filter.
     * @param filter ResourceFilter.
     */
    void DirtyResources(const ResourceFilter& filter);

    /**
     * @brief Synchronously unloads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     */
    void UnloadResources(const std::string& searchMask);

    /**
     * @brief Synchronously unloads all resources matching a filter.
     * @param filter ResourceFilter.
     */
    void UnloadResources(const ResourceFilter& filter);

    /**
     * @brief Asynchronously unloads all resources matching a glob mask.
     * @param searchMask Glob pattern.
     * @param priority   Thread-pool scheduling priority.
     */
    void UnloadResourcesAsync(const std::string& searchMask, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Asynchronously unloads all resources matching a filter.
     * @param filter   ResourceFilter.
     * @param priority Thread-pool scheduling priority.
     */
    void UnloadResourcesAsync(const ResourceFilter& filter, BS::priority_t priority = BS::pr::normal);

    /**
     * @brief Checks whether a file is a valid OTR archive by reading its header signature.
     * @param fileName Path to the file to inspect.
     * @return true if the file starts with a valid OTR signature.
     */
    bool OtrSignatureCheck(const char* fileName);

    /**
     * @brief Returns whether alt-asset (mod) loading is currently enabled.
     * @return true if alternate assets are active.
     */
    bool IsAltAssetsEnabled();

    /**
     * @brief Enables or disables alt-asset (mod) loading.
     * @param isEnabled true to enable, false to disable.
     */
    void SetAltAssetsEnabled(bool isEnabled);

    /**
     * @brief Loads raw file bytes from the archive, bypassing resource deserialization.
     * @param identifier Exact resource identifier.
     * @return Loaded File with raw buffer, or nullptr on failure.
     */
    std::shared_ptr<File> LoadFileProcess(const ResourceIdentifier& identifier);

    /**
     * @brief Loads raw file bytes from the archive by path.
     * @param filePath Virtual path of the file.
     * @return Loaded File with raw buffer, or nullptr on failure.
     */
    std::shared_ptr<File> LoadFileProcess(const std::string& filePath);

    /**
     * @brief Loads raw file bytes from the archive by hash.
     * @param hash Virtual-file hash of the file.
     * @return Loaded File with raw buffer, or nullptr on failure.
     */
    std::shared_ptr<File> LoadFileProcess(uint64_t hash);

    /**
     * @brief Returns the byte size of the payload of a loaded resource.
     * @param resource Shared pointer to the resource.
     * @return Size in bytes, or 0 if the resource is null.
     */
    size_t GetResourceSize(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns the byte size of the payload of a resource identified by path.
     * @param name Virtual path of the resource.
     * @return Size in bytes, or 0 if not found.
     */
    size_t GetResourceSize(const char* name);

    /**
     * @brief Returns the byte size of the payload of a resource identified by CRC.
     * @param crc 64-bit content hash.
     * @return Size in bytes, or 0 if not found.
     */
    size_t GetResourceSize(uint64_t crc);

    /**
     * @brief Returns true if the given resource originated from an alt-assets override.
     * @param resource Shared pointer to the resource.
     */
    bool GetResourceIsCustom(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns true if the resource at the given path is an alt-asset override.
     * @param name Virtual path of the resource.
     */
    bool GetResourceIsCustom(const char* name);

    /**
     * @brief Returns true if the resource identified by CRC is an alt-asset override.
     * @param crc 64-bit content hash.
     */
    bool GetResourceIsCustom(uint64_t crc);

    /**
     * @brief Returns a type-erased raw pointer to the resource payload.
     * @param resource Shared pointer to the resource.
     * @return Void pointer to the payload, or nullptr if the resource is null.
     */
    void* GetResourceRawPointer(std::shared_ptr<IResource> resource);

    /**
     * @brief Returns a type-erased raw pointer to the payload of a resource by path.
     * @param name Virtual path of the resource.
     * @return Void pointer to the payload, or nullptr if not found.
     */
    void* GetResourceRawPointer(const char* name);

    /**
     * @brief Returns a type-erased raw pointer to the payload of a resource by CRC.
     * @param crc 64-bit content hash.
     * @return Void pointer to the payload, or nullptr if not found.
     */
    void* GetResourceRawPointer(uint64_t crc);

  protected:
    /**
     * @brief Component initialization hook. Mounts archives and starts the thread pool.
     *
     * Expected initArgs keys:
     * - "archivePaths" (array of strings): paths to OTR/O2R archive files or directories.
     * - "validHashes"  (array of uint32): acceptable game-version hashes; empty = all accepted.
     */
    void OnInit(const nlohmann::json& initArgs = nlohmann::json::object()) override;

    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResourcesProcess(const ResourceFilter& filter);
    void UnloadResourcesProcess(const ResourceFilter& filter);
    std::variant<ResourceLoadError, std::shared_ptr<IResource>> CheckCache(const ResourceIdentifier& identifier,
                                                                           bool loadExact = false);
    std::variant<ResourceLoadError, std::shared_ptr<IResource>> CheckCache(const std::string& filePath,
                                                                           bool loadExact = false);

    std::shared_ptr<IResource> GetCachedResource(std::variant<ResourceLoadError, std::shared_ptr<IResource>> cacheLine);

    /**
     * @brief Resolves the `.meta` beside this identifier, if its target should load instead.
     *
     * The real asset at the identifier and the `.meta`'s target are both ranked by the archive
     * holding them, and the higher one loads. A tie goes to the `.meta`.
     *
     * @return Init data whose Identifier names the file to load, or nullptr if no `.meta` wins.
     */
    std::shared_ptr<ResourceInitData> ResolveMetaAlias(const ResourceIdentifier& identifier);

  private:
    friend class Context;
    friend struct ResourceManagerLifecycleProbe;
    using CacheEntry = std::variant<ResourceLoadError, std::shared_ptr<IResource>>;
    using Cache = std::unordered_map<ResourceIdentifier, CacheEntry, ResourceIdentifierHash>;

    struct Dependencies {
        std::shared_ptr<ArchiveManager> Archives;
        std::shared_ptr<ResourceLoader> Loader;
    };
    using PendingJob = std::function<void(ResourceManager*, const Dependencies&)>;

    struct PendingJobNode {
        PendingJob Job;
        PendingJobNode* Next = nullptr;
    };

    struct DisposalLane {
        std::once_flag Start;
        std::mutex Mutex;
        std::condition_variable Changed;
        PendingJobNode* Head = nullptr;
        PendingJobNode* Tail = nullptr;
        size_t Pending = 0;
        size_t Waiters = 0;
        bool Stopping = false;
    };

    enum class Lifecycle { Open, AdmissionClosed, Draining, Finalizing, Closed };
    struct LifecycleState {
        std::mutex Mutex;
        std::condition_variable Retired;
        Lifecycle Phase = Lifecycle::Open;
        std::thread::id ShutdownThread;
        size_t ActiveOperations = 0;
        size_t LiveLeases = 0;
        size_t ShutdownWaiters = 0;
        size_t DrainDeferrals = 0;
        size_t NextJobId = 0;
        std::unordered_map<size_t, std::unique_ptr<PendingJobNode>> PendingJobs;
        std::shared_ptr<DisposalLane> Disposals = std::make_shared<DisposalLane>();
    };

    class ContextShutdownBatch {
      public:
        ContextShutdownBatch() = default;
        ContextShutdownBatch(const ContextShutdownBatch&) = delete;
        ContextShutdownBatch& operator=(const ContextShutdownBatch&) = delete;
        ContextShutdownBatch(ContextShutdownBatch&& other) noexcept;
        ContextShutdownBatch& operator=(ContextShutdownBatch&&) = delete;
        ~ContextShutdownBatch();

        void Release() noexcept;

      private:
        friend class ResourceManager;
        explicit ContextShutdownBatch(std::vector<std::shared_ptr<LifecycleState>> states);
        std::vector<std::shared_ptr<LifecycleState>> mStates;
        bool mArmed = false;
    };

    struct QueueStub {
        ~QueueStub();
        std::weak_ptr<LifecycleState> State;
        size_t Id = 0;
    };

    // Both direct calls and queue claims acquire a lease before touching dependencies. Internal
    // calls reuse the snapshot so admitted work can finish after admission has closed.
    class Operation {
      public:
        explicit Operation(ResourceManager& manager);
        Operation(LifecycleState& state, const std::weak_ptr<Component>& owner, size_t jobId);
        ~Operation();
        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;

        explicit operator bool() const;
        static bool HasCurrent();
        static bool IsCurrent(const ResourceManager& manager);
        void Run();

        Dependencies Deps;

      private:
        void BeginLocked(ResourceManager& manager, std::shared_ptr<Component> owner);
        static thread_local Operation* sCurrent;
        Operation* mPrevious = nullptr;
        ResourceManager* mManager = nullptr;
        std::shared_ptr<Component> mKeepAlive;
        std::unique_ptr<PendingJobNode> mJob;
    };

    bool IsOnExecutor() const;
    bool ShouldLoadInline() const;
    static ContextShutdownBatch ClaimContextShutdown(const std::vector<std::shared_ptr<ResourceManager>>& managers);
    static void CloseForContext(const std::vector<std::shared_ptr<ResourceManager>>& managers);
    void CloseAdmissionAndCancelQueued() noexcept;
    void CloseAdmissionAndCancelQueuedLocked() noexcept;
    bool ShutdownImpl(bool waitForLeaseOwners);
    bool StartDisposalLane();
    static void RunDisposalLane(const std::shared_ptr<DisposalLane>& lane);
    static void EnqueueDisposalLocked(LifecycleState& state, std::unique_ptr<PendingJobNode> node) noexcept;
    static void StopDisposalLane(const std::shared_ptr<DisposalLane>& lane) noexcept;
    bool WaitForDeferredDisposals();
    bool BeginFinalizationLocked();
    void FinishOperation();
    void FinishShutdown();
    bool QueueJob(PendingJob& job, BS::priority_t priority);
    template <typename Work> auto Submit(Work work, BS::priority_t priority);

    std::shared_ptr<File> LoadFile(const Dependencies& deps, const ResourceIdentifier& identifier);
    std::shared_ptr<ResourceInitData> ResolveMetaAlias(const Dependencies& deps, const ResourceIdentifier& identifier);
    std::shared_ptr<IResource> LoadResourceInline(const Dependencies& deps, const ResourceIdentifier& identifier,
                                                  bool loadExact = false,
                                                  std::shared_ptr<ResourceInitData> initData = nullptr);
    template <typename Result> Result ReadResource(const ResourceIdentifier& identifier, Result (IResource::*read)());
    std::shared_ptr<IResource> LoadResourceImpl(const Dependencies& deps, const ResourceIdentifier& identifier,
                                                bool loadExact, std::shared_ptr<ResourceInitData> initData);
    std::shared_ptr<std::vector<std::shared_ptr<IResource>>> LoadResourcesImpl(const Dependencies& deps,
                                                                               const ResourceFilter& filter);
    void UnloadResourcesImpl(const Dependencies& deps, const ResourceFilter& filter);
    bool WriteResourceImpl(const Dependencies& deps, const ResourceIdentifier& identifier,
                           const std::vector<uint8_t>& data, bool unloadFile);
    void ReplaceCacheEntry(const ResourceIdentifier& identifier, CacheEntry value);
    size_t EraseCacheEntry(const ResourceIdentifier& identifier);

    // The pool remains owned even after retirement. Only the pool's final owner destroys it.
    const std::shared_ptr<ThreadPool> mThreadPool;
    const std::shared_ptr<Keystore> mKeystore;
    const std::shared_ptr<LifecycleState> mState = std::make_shared<LifecycleState>();
    Dependencies mDependencies;

    Cache mResourceCache;
    struct LoadState {
        size_t active = 0;
        uint64_t generation = 0;
    };

    // The record exists only while at least one load can publish this exact key.
    class PendingLoad {
      public:
        PendingLoad(ResourceManager& manager, const ResourceIdentifier& identifier);
        ~PendingLoad();
        PendingLoad(const PendingLoad&) = delete;
        PendingLoad& operator=(const PendingLoad&) = delete;

        const ResourceIdentifier& Identifier() const {
            return mIdentifier;
        }

        uint64_t Generation() const {
            return mGeneration;
        }

      private:
        ResourceManager& mManager;
        // A resource factory may mutate the caller's override metadata.
        const ResourceIdentifier mIdentifier;
        uint64_t mGeneration;
    };

    std::unordered_map<ResourceIdentifier, LoadState, ResourceIdentifierHash> mPendingLoads;
    void InvalidatePendingLoad(const ResourceIdentifier& identifier);
    std::shared_ptr<IResource> PublishResource(const PendingLoad& pending, std::shared_ptr<IResource> resource);
    std::mutex mMutex;
    std::atomic<bool> mAltAssetsEnabled = false;
    // Private information for which owner and archive are default.
    uintptr_t mDefaultCacheOwner = 0;
    std::shared_ptr<Archive> mDefaultCacheArchive = nullptr;
};
} // namespace Ship
