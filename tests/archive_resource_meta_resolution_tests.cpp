#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <fstream>
#include <spdlog/spdlog.h>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "libultraship/bridge/consolevariablebridge.h"
#include "libultraship/bridge/UltraBridge.h"
#include "ship/config/Config.h"
#include "ship/core/Context.h"
#include "ship/log/Logger.h"
#ifdef ENABLE_SCRIPTING
#include "ship/scripting/ScriptLoader.h"
#endif
#ifdef INCLUDE_MPQ_SUPPORT
#include <StormLib.h>
#include "ship/resource/archive/OtrArchive.h"
#endif
#include "ship/resource/File.h"
#include "ship/resource/Resource.h"
#include "ship/resource/ResourceLoader.h"
#include "ship/resource/ResourceManager.h"
#include "ship/resource/ResourceType.h"
#include "ship/resource/archive/Archive.h"
#include "ship/resource/archive/ArchiveManager.h"
#include "ship/resource/archive/FolderArchive.h"
#include "ship/resource/factory/BlobFactory.h"
#include "ship/resource/type/Blob.h"
#include "ship/utils/StrHash64.h"
#include "ship/utils/binarytools/endianness.h"
#include "ship/thread/OffPoolFinalizer.h"

#include "archive_resource_fixtures.h"

namespace {

const std::string kBase = "textures/base.bin";
const std::string kBaseMeta = kBase + ".meta";
const std::string kAlias = "textures/alias.bin";

constexpr size_t kBlobPadding = 16;

std::string BlobBody(const std::string& payload) {
    const uint32_t size = static_cast<uint32_t>(payload.size());
    std::string body(sizeof(uint32_t), '\0');
    std::memcpy(body.data(), &size, sizeof(uint32_t));
    return body + payload;
}

std::string BareBlob(const std::string& payload) {
    return BlobBody(payload);
}

std::string HeaderedBlob(const std::string& payload) {
    std::string header(OTR_HEADER_SIZE, '\0');
    header[0] = static_cast<char>(Ship::Endianness::Native);
    const uint32_t type = static_cast<uint32_t>(Ship::ResourceType::Blob);
    std::memcpy(header.data() + 4, &type, sizeof(uint32_t));
    return header + BlobBody(payload);
}

std::string MetaJson(const std::string& targetPath, bool isCustom = false) {
    std::string json = R"({"type":"Blob","format":"Binary","version":0)";
    if (!targetPath.empty()) {
        json += R"(,"path":")" + targetPath + R"(")";
    }
    if (isCustom) {
        json += R"(,"isCustom":true)";
    }
    return json + "}";
}

class UnreadableFileArchive : public LusTest::TestRamArchive {
  public:
    UnreadableFileArchive(const std::string& path, const std::unordered_map<std::string, std::string>& files,
                          std::string unreadable)
        : LusTest::TestRamArchive(path, files), mUnreadable(std::move(unreadable)) {
    }

    using LusTest::TestRamArchive::LoadFile;

    std::shared_ptr<Ship::File> LoadFile(const std::string& filePath) override {
        return filePath == mUnreadable ? nullptr : LusTest::TestRamArchive::LoadFile(filePath);
    }

  private:
    std::string mUnreadable;
};

class GatedFileArchive final : public LusTest::TestRamArchive {
  public:
    GatedFileArchive(std::string path, std::string content, bool unreadable)
        : TestRamArchive("ram://gated", { { path, std::move(content) } }), mPath(std::move(path)),
          mUnreadable(unreadable), mReleaseFuture(mRelease.get_future()) {
    }

    std::future<void> Entered() {
        return mEntered.get_future();
    }

    void Release() {
        mRelease.set_value();
    }

    std::shared_ptr<Ship::File> LoadFile(const std::string& path) override {
        if (path == mPath) {
            if (mFirst.exchange(false)) {
                mEntered.set_value();
                mReleaseFuture.wait();
            }
            if (mUnreadable) {
                return nullptr;
            }
        }
        return TestRamArchive::LoadFile(path);
    }

  private:
    std::string mPath;
    bool mUnreadable;
    std::atomic_bool mFirst{ true };
    std::promise<void> mEntered;
    std::promise<void> mRelease;
    std::future<void> mReleaseFuture;
};

class RenamingBlobFactory final : public Ship::ResourceFactoryBinary {
  public:
    std::shared_ptr<Ship::IResource> ReadResource(std::shared_ptr<Ship::File> file,
                                                  std::shared_ptr<Ship::ResourceInitData> initData) override {
        initData->Identifier.SetPath(kAlias);
        return Ship::ResourceFactoryBinaryBlobV0().ReadResource(std::move(file), std::move(initData));
    }
};

struct MetaAliasHarness {
    MetaAliasHarness()
        : base(), threadPool(std::make_shared<Ship::ThreadPool>(1)),
          manager(std::make_shared<Ship::ResourceManager>(threadPool)) {
        manager->Init({ { "archivePaths", std::vector<std::string>{ base.GetPath().string() } },
                        { "validHashes", std::vector<uint32_t>{} } });
        manager->GetResourceLoader()->RegisterResourceFactory(std::make_shared<Ship::ResourceFactoryBinaryBlobV0>(),
                                                              RESOURCE_FORMAT_BINARY, "Blob",
                                                              static_cast<uint32_t>(Ship::ResourceType::Blob), 0);
    }

    void Mount(const std::string& name, const std::unordered_map<std::string, std::string>& files) {
        manager->GetArchiveManager()->AddArchive(LusTest::LoadedArchive("ram://" + name, files));
    }

    void Mount(const std::shared_ptr<Ship::Archive>& archive) {
        archive->Load();
        manager->GetArchiveManager()->AddArchive(archive);
    }

    std::string Load(const std::string& path) {
        return PayloadOf(manager->LoadResourceProcess(path));
    }

    std::string Load(const Ship::ResourceIdentifier& identifier) {
        return PayloadOf(manager->LoadResourceProcess(identifier));
    }

    static std::string PayloadOf(const std::shared_ptr<Ship::IResource>& resource) {
        auto blob = std::dynamic_pointer_cast<Ship::Blob>(resource);
        if (blob == nullptr) {
            return "<load failed>";
        }
        if (blob->Data.size() < kBlobPadding) {
            return "<truncated>";
        }
        return std::string(blob->Data.begin(), blob->Data.end() - kBlobPadding);
    }

    LusTest::TempDirectoryArchive base;
    std::shared_ptr<Ship::ThreadPool> threadPool;
    std::shared_ptr<Ship::ResourceManager> manager;
};

} // namespace

// ============================================================
// Single-archive cases
// ============================================================

// One archive ships the real asset, the `.meta` and the target all at once.
//
//   vanilla   base.bin
//   mod       base.bin, alias.bin, base.bin.meta -> alias.bin
//
// Loads alias.bin: one archive supplies both candidates, so its `.meta` decides.
TEST(MetaAliasResolution, OwnMetaOutranksOwnRealAsset) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod",
            { { kBase, HeaderedBlob("mod real") }, { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });

    EXPECT_EQ(h.Load(kBase), "aliased");
}

// A `.meta` whose target is nowhere to be found.
//
//   vanilla   base.bin
//   mod       base.bin, base.bin.meta -> alias.bin
//
// Loads mod's base.bin: with no target there is nothing to alias to, so the real asset remains.
TEST(MetaAliasResolution, FallsBackToRealAssetWhenTargetAbsent) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { kBase, HeaderedBlob("mod real") }, { kBaseMeta, MetaJson(kAlias) } });

    EXPECT_EQ(h.Load(kBase), "mod real");
}

// The higher archive ships no real asset at the requested path, only the alias and its target.
//
//   vanilla   base.bin
//   mod       alias.bin, base.bin.meta -> alias.bin
//
// Loads alias.bin: the alias ranks at mod, which outranks vanilla's real asset.
TEST(MetaAliasResolution, AliasResolvesWithNoRealAssetInItsArchive) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });

    EXPECT_EQ(h.Load(kBase), "aliased");
}

// An archive with only a `.meta`, pointing at a file that does not exist.
//
//   vanilla   base.bin
//   mod       base.bin.meta -> alias.bin
//
// Loads vanilla's base.bin.
TEST(MetaAliasResolution, MetaOnlyArchiveDoesNotShadowLowerRealAsset) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { kBaseMeta, MetaJson(kAlias) } });

    EXPECT_EQ(h.Load(kBase), "vanilla");
}

// No `.meta` involved at all — plain archive priority.
//
//   vanilla   base.bin
//   mod       base.bin
//
// Loads mod's base.bin: the highest-ranked real asset.
TEST(MetaAliasResolution, RealAssetLoadsWhenNoMetaExists) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { kBase, HeaderedBlob("mod real") } });

    EXPECT_EQ(h.Load(kBase), "mod real");
}

// An alias target that still carries its OTR header.
//
//   vanilla   base.bin
//   mod       alias.bin (headered), base.bin.meta -> alias.bin
//
// Loads alias.bin's payload: init data from a `.meta` skips the legacy header parse, so the
// header has to be stepped over or the factory reads it as payload.
TEST(MetaAliasResolution, HeaderedAliasTargetSkipsOtrHeader) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, HeaderedBlob("aliased") } });

    EXPECT_EQ(h.Load(kBase), "aliased");
}

// ============================================================
// Layered cases
// ============================================================

// The `.meta`, the real asset and the target spread across three archives.
//
//   vanilla     base.bin
//   10-meta     base.bin.meta -> alias.bin
//   20-real     base.bin
//   30-target   alias.bin
//
// Loads alias.bin: the alias ranks where its target lives (30), above the real asset at 20.
TEST(MetaAliasResolution, AliasTargetInHigherArchiveOutranksRealAsset) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("10-meta", { { kBaseMeta, MetaJson(kAlias) } });
    h.Mount("20-real", { { kBase, HeaderedBlob("mod real") } });
    h.Mount("30-target", { { kAlias, BareBlob("aliased") } });

    EXPECT_EQ(h.Load(kBase), "aliased");
}

// The same stack with the target archive removed and the `.meta` left untouched.
//
//   vanilla   base.bin
//   10-meta   base.bin.meta -> alias.bin
//   20-real   base.bin
//
// Loads 20-real's base.bin.
TEST(MetaAliasResolution, AliasFallsBackWhenTargetArchiveDropped) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("10-meta", { { kBaseMeta, MetaJson(kAlias) } });
    h.Mount("20-real", { { kBase, HeaderedBlob("mod real") } });

    EXPECT_EQ(h.Load(kBase), "mod real");
}

// A real asset ranked above the alias target.
//
//   vanilla              base.bin
//   10-meta-and-target   alias.bin, base.bin.meta -> alias.bin
//   20-real              base.bin
//
// Loads 20-real's base.bin: the alias ranks where its target lives (10), which loses to a real
// asset at 20.
TEST(MetaAliasResolution, RealAssetOutranksLowerAliasTarget) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("10-meta-and-target", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });
    h.Mount("20-real", { { kBase, HeaderedBlob("mod real") } });

    EXPECT_EQ(h.Load(kBase), "mod real");
}

// A `.meta` pointing down the stack at a target below itself.
//
//   vanilla     base.bin
//   10-target   alias.bin
//   20-meta     base.bin.meta -> alias.bin
//
// Loads alias.bin: the target is resolved across every mounted archive, not just from the
// `.meta`'s own archive upward.
TEST(MetaAliasResolution, AliasTargetBelowTheMetaStillResolves) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("10-target", { { kAlias, BareBlob("aliased") } });
    h.Mount("20-meta", { { kBaseMeta, MetaJson(kAlias) } });

    EXPECT_EQ(h.Load(kBase), "aliased");
}

// ============================================================
// Resolution details
// ============================================================

// A `.meta` with no "path" key, beside a resource that carries no init data of its own.
//
//   archive   base.bin (no OTR header), base.bin.meta (no "path")
//
// Loads base.bin: the `.meta` provides its init data.
TEST(MetaAliasResolution, MetaProvidesInitDataForHeaderlessResource) {
    MetaAliasHarness h;
    h.Mount("archive", { { kBase, BareBlob("base") }, { kBaseMeta, MetaJson("") } });

    EXPECT_EQ(h.Load(kBase), "base");
}

// A `.meta` declaring its target custom.
//
//   archive   alias.bin, base.bin.meta -> alias.bin ("isCustom": true)
//
// Loads alias.bin as custom.
TEST(MetaAliasResolution, MetaCanDeclareIsCustom) {
    MetaAliasHarness h;
    h.Mount("archive", { { kBaseMeta, MetaJson(kAlias, /*isCustom=*/true) }, { kAlias, BareBlob("aliased") } });

    auto resource = h.manager->LoadResourceProcess(kBase);
    ASSERT_NE(resource, nullptr);
    EXPECT_TRUE(h.manager->GetResourceIsCustom(resource));
}

// The same `.meta` without an "isCustom" key.
//
//   archive   alias.bin, base.bin.meta -> alias.bin
//
// Loads alias.bin as non-custom.
TEST(MetaAliasResolution, AliasedResourceIsNotCustomByDefault) {
    MetaAliasHarness h;
    h.Mount("archive", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });

    auto resource = h.manager->LoadResourceProcess(kBase);
    ASSERT_NE(resource, nullptr);
    EXPECT_FALSE(h.manager->GetResourceIsCustom(resource));
}

// A request by CRC64 rather than by path.
//
//   archive   alias.bin, base.bin.meta -> alias.bin
//
// Loads alias.bin.
TEST(MetaAliasResolution, HashIdentifiedRequestResolvesMeta) {
    MetaAliasHarness h;
    h.Mount("archive", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });

    EXPECT_EQ(h.Load(Ship::ResourceIdentifier(CRC64(kBase.c_str()), 0, nullptr)), "aliased");
}

// An alias target that is indexed but cannot be served — a zero-byte zip entry, or a folder
// entry deleted since it was indexed.
//
//   vanilla   base.bin
//   mod       alias.bin (indexed, unreadable), base.bin.meta -> alias.bin
//
// Loads vanilla's base.bin.
TEST(MetaAliasResolution, UnreadableAliasTargetFallsBackToRealAsset) {
    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount(
        std::make_shared<UnreadableFileArchive>("ram://mod",
                                                std::unordered_map<std::string, std::string>{
                                                    { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } },
                                                kAlias));

    EXPECT_EQ(h.Load(kBase), "vanilla");
}

// Unloading an archive whose `.meta` produced a cached resource.
//
//   archive   alias.bin, base.bin.meta -> alias.bin
//
// Evicts the resource cached at base.bin.
TEST(MetaAliasResolution, UnloadEvictsResourceReachedThroughMeta) {
    MetaAliasHarness h;
    h.Mount("archive", { { kBaseMeta, MetaJson(kAlias) }, { kAlias, BareBlob("aliased") } });

    ASSERT_EQ(h.Load(kBase), "aliased");
    ASSERT_NE(h.manager->GetCachedResource(kBase), nullptr);

    h.manager->UnloadResources("*");

    EXPECT_EQ(h.manager->GetCachedResource(kBase), nullptr);
}

// An alias shipped under alt/, unloaded by directory the way a loading zone does. The request has
// no alt/ prefix — LoadResourceProcess prepends it, so the resource caches under the alt path.
//
//   vanilla   base.bin
//   mod       alt/alias.bin, alt/base.bin.meta -> alt/alias.bin
//
// Evicts the resource cached at alt/base.bin.
TEST(MetaAliasResolution, AltDirectoryUnloadEvictsAliasedResource) {
    const std::string altBase = Ship::IResource::gAltAssetPrefix + kBase;
    const std::string altAlias = Ship::IResource::gAltAssetPrefix + kAlias;

    MetaAliasHarness h;
    h.Mount("vanilla", { { kBase, HeaderedBlob("vanilla") } });
    h.Mount("mod", { { altBase + ".meta", MetaJson(altAlias) }, { altAlias, BareBlob("aliased") } });
    h.manager->SetAltAssetsEnabled(true);

    ASSERT_EQ(h.Load(kBase), "aliased");
    ASSERT_NE(h.manager->GetCachedResource(altBase), nullptr);

    h.manager->UnloadResources(Ship::IResource::gAltAssetPrefix + "*");

    EXPECT_EQ(h.manager->GetCachedResource(altBase), nullptr);
}

TEST(ResourceBulkLoad, CompletesWithOneWorker) {
    MetaAliasHarness h;
    h.Mount("bulk", { { "bulk/first.bin", HeaderedBlob("first") }, { "bulk/second.bin", HeaderedBlob("second") } });

    auto result = h.manager->LoadResourcesAsync("bulk/*");

    ASSERT_EQ(result.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    const auto loaded = result.get();
    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(loaded->size(), 2u);
    std::unordered_set<std::string> payloads;
    for (const auto& resource : *loaded) {
        payloads.insert(MetaAliasHarness::PayloadOf(resource));
    }
    EXPECT_EQ(payloads, (std::unordered_set<std::string>{ "first", "second" }));
}

TEST(ResourceBulkLoad, PreservesAWarmBaseWhenTheAlternateIsUncached) {
    MetaAliasHarness h;
    const std::string altBase = Ship::IResource::gAltAssetPrefix + kBase;
    h.Mount("textures", { { kBase, HeaderedBlob("base") }, { altBase, HeaderedBlob("alternate") } });
    ASSERT_EQ(h.Load(kBase), "base");
    h.manager->SetAltAssetsEnabled(true);

    const auto loaded = h.manager->LoadResourcesAsync(kBase).get();

    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(loaded->size(), 1u);
    EXPECT_EQ(MetaAliasHarness::PayloadOf(loaded->front()), "base");
    EXPECT_EQ(h.manager->GetCachedResource(altBase, true), nullptr);
}

namespace Ship {
struct ThreadPoolSubmissionProbe {
    static void SetLauncher(ThreadPool& pool, std::future<void> (*launch)(std::function<void()>)) {
        pool.mLaunchSubmissionWorker = launch;
    }
};

struct ResourceManagerLifecycleProbe {
    static bool WaitForPendingJob(ResourceManager& manager, std::chrono::seconds timeout) {
        auto& state = *manager.mState;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        do {
            {
                const std::lock_guard lock(state.Mutex);
                if (!state.PendingJobs.empty()) {
                    return true;
                }
            }
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }

    static bool WaitForBlockingShutdown(ResourceManager& manager, std::chrono::seconds timeout, size_t count = 1) {
        auto& state = *manager.mState;
        std::unique_lock lock(state.Mutex);
        return state.Retired.wait_for(lock, timeout, [&] { return state.ShutdownWaiters >= count; });
    }

    static bool WaitForDisposalFence(ResourceManager& manager, std::chrono::seconds timeout) {
        auto lane = manager.mState->Disposals;
        std::unique_lock lock(lane->Mutex);
        return lane->Changed.wait_for(lock, timeout, [&] { return lane->Waiters != 0; });
    }

    static void ReuseNextJobId(ResourceManager& manager, size_t id) {
        const std::lock_guard lock(manager.mState->Mutex);
        manager.mState->NextJobId = id;
    }

    static void SeedCache(ResourceManager& manager, const std::string& path, std::shared_ptr<IResource> resource) {
        manager.ReplaceCacheEntry(ResourceIdentifier(path), std::move(resource));
    }

    static std::unique_lock<std::mutex> LockLifecycle(ResourceManager& manager) {
        return std::unique_lock(manager.mState->Mutex);
    }

    static auto ClaimContextShutdown(const std::vector<std::shared_ptr<ResourceManager>>& managers) {
        return ResourceManager::ClaimContextShutdown(managers);
    }

    static void CloseAdmissionAndCancelQueued(ResourceManager& manager) {
        manager.CloseAdmissionAndCancelQueued();
    }
};
} // namespace Ship

namespace {
using namespace std::chrono_literals;
constexpr auto kLifecycleTimeout = 5s;

class LoadGate {
  public:
    void Hold() {
        mEntered.set_value();
        EXPECT_EQ(mResume.get_future().wait_for(kLifecycleTimeout), std::future_status::ready);
    }

    bool WaitUntilEntered() {
        return mEntered.get_future().wait_for(kLifecycleTimeout) == std::future_status::ready;
    }

    void Release() {
        mResume.set_value();
    }

  private:
    std::promise<void> mEntered;
    std::promise<void> mResume;
};

std::atomic<size_t> sSubmissionLaunches = 0;

std::future<void> FailSubmissionLaunch(std::function<void()>) {
    ++sSubmissionLaunches;
    throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
}

std::future<void> CountSubmissionLaunch(std::function<void()> worker) {
    ++sSubmissionLaunches;
    return std::async(std::launch::async, std::move(worker));
}

bool WaitForQueuedTickets(BS::thread_pool& pool, size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + kLifecycleTimeout;
    do {
        if (pool.get_tasks_queued() == count) {
            return true;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

class PriorityRecordingArchive : public LusTest::TestRamArchive {
  public:
    PriorityRecordingArchive(const std::unordered_map<std::string, std::string>& files, BS::thread_pool* executor)
        : TestRamArchive("ram://nested-priority", files), mExecutor(executor) {
    }

    std::shared_ptr<Ship::File> LoadFile(const std::string& filePath) override {
        if (filePath.starts_with("nested/")) {
            EXPECT_EQ(BS::this_thread::get_pool(), mExecutor);
            Priorities.push_back(filePath.starts_with("nested/high/") ? BS::pr::high : BS::pr::low);
        }
        return TestRamArchive::LoadFile(filePath);
    }

    std::vector<BS::priority_t> Priorities;

  private:
    BS::thread_pool* mExecutor;
};

class GatedFolderLookup : public LusTest::TestRamArchive {
  public:
    GatedFolderLookup(std::shared_ptr<Ship::FolderArchive> folder, LoadGate& gate)
        : mFolder(std::move(folder)), mGate(gate) {
    }

    std::shared_ptr<Ship::File> LoadFile(uint64_t hash) override {
        mGate.Hold();
        return mFolder->LoadFile(hash);
    }

  private:
    std::shared_ptr<Ship::FolderArchive> mFolder;
    LoadGate& mGate;
};

class ReentrantResource : public Ship::IResource {
  public:
    explicit ReentrantResource(std::function<void()> onDestroy) : IResource(nullptr), mOnDestroy(std::move(onDestroy)) {
    }

    ~ReentrantResource() override {
        mOnDestroy();
    }

    void* GetRawPointer() override {
        return nullptr;
    }

    size_t GetPointerSize() override {
        return 0;
    }

  private:
    std::function<void()> mOnDestroy;
};

class DestructionCallbackComponent : public Ship::Component {
  public:
    explicit DestructionCallbackComponent(std::function<void()> callback)
        : Component("DestructionCallback"), mCallback(std::move(callback)) {
    }

    ~DestructionCallbackComponent() override {
        mCallback();
    }

  private:
    std::function<void()> mCallback;
};

class CallbackArchive : public LusTest::TestRamArchive {
  public:
    explicit CallbackArchive(std::function<void()> onDestroy) : mOnDestroy(std::move(onDestroy)) {
    }

    ~CallbackArchive() {
        mOnDestroy();
    }

  private:
    std::function<void()> mOnDestroy;
};

class SizeCallbackResource : public Ship::IResource {
  public:
    explicit SizeCallbackResource(std::function<size_t()> readSize)
        : IResource(nullptr), mReadSize(std::move(readSize)) {
    }

    void* GetRawPointer() override {
        return nullptr;
    }

    size_t GetPointerSize() override {
        return mReadSize();
    }

  private:
    std::function<size_t()> mReadSize;
};

class GatedAccessorResource : public Ship::IResource {
  public:
    GatedAccessorResource(std::shared_ptr<Ship::ResourceInitData> initData, LoadGate& gate, int& value)
        : IResource(std::move(initData)), mGate(gate), mValue(value) {
    }

    void* GetRawPointer() override {
        ReadBridge();
        return &sData;
    }

    size_t GetPointerSize() override {
        ReadBridge();
        return sizeof(sData);
    }

    static uint8_t sData;

  private:
    void ReadBridge() {
        mGate.Hold();
        mValue = CVarGetInteger("Lifecycle.BridgeWitness", -1);
    }

    LoadGate& mGate;
    int& mValue;
};

uint8_t GatedAccessorResource::sData = 0;

class GatedAccessorFactory : public Ship::ResourceFactoryBinary {
  public:
    GatedAccessorFactory(LoadGate& gate, int& value) : mGate(gate), mValue(value) {
    }

    std::shared_ptr<Ship::IResource> ReadResource(std::shared_ptr<Ship::File>,
                                                  std::shared_ptr<Ship::ResourceInitData> initData) override {
        return std::make_shared<GatedAccessorResource>(std::move(initData), mGate, mValue);
    }

  private:
    LoadGate& mGate;
    int& mValue;
};

struct BridgeContextHarness {
    BridgeContextHarness()
        : files({ { kBase, HeaderedBlob("native context") } }),
          context(std::make_shared<Ship::Context>("resource lifecycle fixture", "resource-lifecycle")),
          pool(std::make_shared<Ship::ThreadPool>(1)), manager(std::make_shared<Ship::ResourceManager>(pool)) {
        context->SetContext(context);
        auto config = std::make_shared<Ship::Config>((files.GetPath() / "config.json").string());
        auto cvars = std::make_shared<Ship::ConsoleVariable>(config);
        auto bridge = std::make_shared<LUS::UltraBridge>();
        for (const auto& component :
             std::vector<std::shared_ptr<Ship::Component>>{ pool, manager, config, cvars, bridge }) {
            context->GetChildren().Add(component);
        }
        manager->Init({ { "archivePaths", std::vector<std::string>{ files.GetPath().string() } } });
        cvars->SetInteger("Lifecycle.BridgeWitness", 87);
        bridge->UpdateCaches(context);
    }

    LusTest::TempDirectoryArchive files;
    std::shared_ptr<Ship::Context> context;
    std::shared_ptr<Ship::ThreadPool> pool;
    std::shared_ptr<Ship::ResourceManager> manager;
};

class GatedBlobFactory : public Ship::ResourceFactoryBinary {
  public:
    GatedBlobFactory(LoadGate& gate, int& cvar) : mGate(gate), mCvar(cvar) {
    }

    std::shared_ptr<Ship::IResource> ReadResource(std::shared_ptr<Ship::File> file,
                                                  std::shared_ptr<Ship::ResourceInitData> initData) override {
        mGate.Hold();
        mCvar = CVarGetInteger("Lifecycle.BridgeWitness", -1);
        return Ship::ResourceFactoryBinaryBlobV0().ReadResource(std::move(file), std::move(initData));
    }

  private:
    LoadGate& mGate;
    int& mCvar;
};
} // namespace

TEST(ResourceManagerLifecycle, CancelsPausedJobsWithoutRunningSharedExecutor) {
    MetaAliasHarness h;
    auto executor = h.threadPool->Get();
    h.threadPool->Pause();
    auto sentinel = executor->submit_task([] { return 42; }, BS::pr::lowest);
    auto archives = h.manager->GetArchiveManager();
    auto loader = h.manager->GetResourceLoader();
    auto productionArchive = archives->GetArchives()->at(0);
    std::weak_ptr<Ship::ResourceManager> manager = h.manager;
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future();
    auto payload = std::make_shared<CallbackArchive>([release] { release->set_value(); });
    std::weak_ptr<Ship::Archive> queuedPayload = payload;
    auto single = h.manager->LoadResourceAsync({ kBase, 0, payload });
    auto bulk = h.manager->LoadResourcesAsync({ { "*" }, {}, 0, payload });
    h.manager->DirtyResources({ { "*" }, {}, 0, payload });
    h.manager->UnloadResourcesAsync({ { "*" }, {}, 0, payload });
    payload.reset();
    EXPECT_FALSE(queuedPayload.expired());

    h.manager.reset();
    EXPECT_TRUE(manager.expired());
    ASSERT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(queuedPayload.expired());
    ASSERT_EQ(single.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(single.get(), nullptr);
    ASSERT_EQ(bulk.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(bulk.get(), nullptr);
    EXPECT_EQ(sentinel.wait_for(0s), std::future_status::timeout);
    EXPECT_TRUE(executor->is_paused());

    // Lower priority puts the unrelated sentinel after the canceled resource stubs.
    h.threadPool->Unpause();
    ASSERT_EQ(sentinel.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(sentinel.get(), 42);
    EXPECT_TRUE(manager.expired());
    EXPECT_TRUE(queuedPayload.expired());
    EXPECT_EQ(archives->GetArchives()->at(0), productionArchive);
    EXPECT_NE(loader, nullptr);
}

TEST(ResourceManagerLifecycle, DirectProductionHashLoadKeepsDependenciesAcrossClose) {
    MetaAliasHarness h;
    LusTest::TempDirectoryArchive files({ { kBase, "production file bytes" } });
    ASSERT_NE(h.manager->GetArchiveManager()->AddArchive(files.GetPath().string()), nullptr);
    h.threadPool->Pause();
    LoadGate gate;
    auto production = std::make_shared<Ship::FolderArchive>(files.GetPath().string(), h.manager);
    // This instance has no local index. The production hash path must use the mounted VFS.
    ASSERT_FALSE(production->HasFile(CRC64(kBase.c_str())));
    auto gated = std::make_shared<GatedFolderLookup>(std::move(production), gate);
    auto active =
        std::async(std::launch::async, [&] { return h.manager->LoadFileProcess({ CRC64(kBase.c_str()), 0, gated }); });
    ASSERT_TRUE(gate.WaitUntilEntered());
    auto queued = h.manager->LoadResourceAsync(kAlias);
    auto workerClose = h.threadPool->Get()->submit_task([&] { return h.manager->Shutdown(); }, BS::pr::highest);
    h.threadPool->Unpause();
    const auto cancelled = queued.wait_for(kLifecycleTimeout);
    const auto workerReturned = workerClose.wait_for(1s);
    EXPECT_EQ(workerReturned, std::future_status::ready);
    if (workerReturned == std::future_status::ready) {
        EXPECT_FALSE(workerClose.get());
    }
    auto shutdown = std::async(std::launch::async, [&] { return h.manager->Shutdown(); });
    EXPECT_TRUE(Ship::ResourceManagerLifecycleProbe::WaitForBlockingShutdown(*h.manager, kLifecycleTimeout));
    EXPECT_EQ(cancelled, std::future_status::ready);
    if (cancelled == std::future_status::ready) {
        EXPECT_EQ(queued.get(), nullptr);
        EXPECT_EQ(h.manager->LoadFileProcess(CRC64(kBase.c_str())), nullptr);
        EXPECT_EQ(shutdown.wait_for(0s), std::future_status::timeout);
    }
    gate.Release();
    auto file = active.get();
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(std::string(file->Buffer->begin(), file->Buffer->end()), "production file bytes");
    EXPECT_TRUE(shutdown.get());
}

TEST(ResourceManagerLifecycle, CacheDestructionCanReenterWithoutRecaching) {
    MetaAliasHarness h;
    std::weak_ptr<Ship::ResourceManager> weakManager = h.manager;
    std::weak_ptr<Ship::IResource> attemptedRecache;
    int destroyed = 0;
    h.manager->CacheExternalResource("evict", std::make_shared<ReentrantResource>([&] {
                                         ++destroyed;
                                         EXPECT_EQ(h.manager->GetCachedResource("evict"), nullptr);
                                     }));
    EXPECT_EQ(h.manager->UnloadResource("evict"), 1u);
    EXPECT_EQ(destroyed, 1);

    h.manager->CacheExternalResource("trigger", std::make_shared<ReentrantResource>([&, manager = h.manager] {
                                         ++destroyed;
                                         EXPECT_FALSE(manager->Shutdown());
                                         EXPECT_EQ(manager->GetCachedResource("trigger"), nullptr);
                                         auto replacement =
                                             std::make_shared<ReentrantResource>([&, manager] { ++destroyed; });
                                         attemptedRecache = replacement;
                                         manager->CacheExternalResource("recache", std::move(replacement));
                                     }));
    EXPECT_TRUE(h.manager->Shutdown());
    EXPECT_EQ(destroyed, 3);
    EXPECT_TRUE(attemptedRecache.expired());
    EXPECT_EQ(h.manager->GetCachedResource("recache"), nullptr);
    h.manager.reset();
    EXPECT_TRUE(weakManager.expired());
}

TEST(ResourceManagerLifecycle, ExactWorkerLoadsColdAndFinishesReentrantShutdown) {
    MetaAliasHarness h;
    const std::string coldPath = "textures/cold-only.bin";
    h.Mount("worker", { { kBase, HeaderedBlob("base") },
                        { "alt/" + kBase, HeaderedBlob("alternate") },
                        { coldPath, HeaderedBlob("cold bulk item") } });
    h.manager->SetAltAssetsEnabled(true);
    auto worker = h.threadPool->Get()->submit_task([&] {
        auto requestOverride = std::make_shared<Ship::ResourceInitData>();
        requestOverride->Type = static_cast<uint32_t>(Ship::ResourceType::None);
        auto exact = h.manager->LoadResource("__OTR__" + kBase, true, requestOverride);
        EXPECT_EQ(MetaAliasHarness::PayloadOf(exact), "base");
        EXPECT_EQ(h.manager->LoadResource(kBase, true), exact);
        EXPECT_EQ(h.manager->LoadResource(kBase), exact);
        auto alternate = h.manager->LoadResource("alt/" + kBase, true);
        EXPECT_EQ(MetaAliasHarness::PayloadOf(alternate), "alternate");
        EXPECT_EQ(h.manager->LoadResource(kBase), alternate);
        EXPECT_EQ(h.manager->LoadResource(kBase, true), exact);
        EXPECT_EQ(h.manager->GetCachedResource(coldPath, true), nullptr);
        auto bulk = h.manager->LoadResources(Ship::ResourceFilter({ kBase, coldPath }, {}, 0, nullptr));
        ASSERT_NE(bulk, nullptr);
        ASSERT_EQ(bulk->size(), 2u);
        std::vector<std::string> payloads;
        for (const auto& resource : *bulk) {
            payloads.push_back(MetaAliasHarness::PayloadOf(resource));
        }
        std::sort(payloads.begin(), payloads.end());
        EXPECT_EQ(payloads, (std::vector<std::string>{ "alternate", "cold bulk item" }));
        EXPECT_EQ(MetaAliasHarness::PayloadOf(h.manager->GetCachedResource(coldPath, true)), "cold bulk item");

        auto pending = h.manager->LoadResourceAsync(kAlias);
        h.manager->CacheExternalResource("worker-close", std::make_shared<ReentrantResource>([&] {
                                             EXPECT_FALSE(h.manager->Shutdown());
                                             ASSERT_EQ(pending.wait_for(0s), std::future_status::ready);
                                             EXPECT_EQ(pending.get(), nullptr);
                                         }));
        EXPECT_EQ(h.manager->UnloadResource("worker-close"), 1u);
        EXPECT_TRUE(h.manager->Shutdown());
        EXPECT_EQ(h.manager->LoadResource(kBase), nullptr);
    });
    ASSERT_EQ(worker.wait_for(kLifecycleTimeout), std::future_status::ready);
    worker.get();
    EXPECT_TRUE(h.manager->Shutdown());
}

TEST(ResourceManagerLifecycle, LastExecutorOwnerCanRetireOnItsWorker) {
    MetaAliasHarness h;
    std::weak_ptr<Ship::ResourceManager> manager = h.manager;
    auto executor = h.threadPool->Get();
    std::promise<void> releaseWorker;
    auto worker = executor->submit_task(
        [manager = std::make_shared<std::shared_ptr<Ship::ResourceManager>>(std::move(h.manager)),
         release = releaseWorker.get_future().share()] {
            release.wait();
            manager->reset();
        },
        BS::pr::highest);
    auto releasedPoolPayload = std::make_shared<std::promise<bool>>();
    auto released = releasedPoolPayload->get_future();
    auto ran = std::make_shared<std::atomic<bool>>(false);
    auto queuePayload =
        std::shared_ptr<void>(nullptr, [releasedPoolPayload, ran](void*) { releasedPoolPayload->set_value(*ran); });
    executor->detach_task([pool = executor.get(), queuePayload] { pool->pause(); }, BS::pr::high);
    executor->detach_task([queuePayload, ran] { *ran = true; });
    queuePayload.reset();
    h.threadPool.reset();
    executor.reset();
    releaseWorker.set_value();

    ASSERT_EQ(worker.wait_for(kLifecycleTimeout), std::future_status::ready);
    worker.get();
    EXPECT_TRUE(manager.expired());
    ASSERT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_FALSE(released.get());
}

TEST(ResourceManagerLifecycle, WorkerReleasingAnotherPoolUsesTheDestinationLane) {
    auto a = std::make_shared<Ship::ThreadPool>(1);
    auto b = std::make_shared<Ship::ThreadPool>(1);
    auto aExecutor = a->Get();
    auto bExecutor = b->Get();

    std::promise<void> bEntered;
    auto entered = bEntered.get_future();
    std::promise<void> releaseB;
    auto release = releaseB.get_future().share();
    auto bWorker = bExecutor->submit_task([&bEntered, release] {
        bEntered.set_value();
        release.wait();
    });
    ASSERT_EQ(entered.wait_for(kLifecycleTimeout), std::future_status::ready);

    auto payloadRetired = std::make_shared<std::promise<bool>>();
    auto retired = payloadRetired->get_future();
    bExecutor->pause();
    auto marker = std::shared_ptr<void>(
        nullptr, [payloadRetired](void*) { payloadRetired->set_value(!BS::this_thread::get_pool()); });
    bExecutor->detach_task([marker] {});
    marker.reset();
    bExecutor.reset();

    auto lastB = std::make_shared<std::shared_ptr<Ship::ThreadPool>>(std::move(b));
    auto aWorker = aExecutor->submit_task([lastB, &releaseB] {
        lastB->reset();
        releaseB.set_value();
    });
    ASSERT_EQ(aWorker.wait_for(kLifecycleTimeout), std::future_status::ready);
    aWorker.get();
    ASSERT_EQ(bWorker.wait_for(kLifecycleTimeout), std::future_status::ready);
    bWorker.get();
    ASSERT_EQ(retired.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(retired.get());
}

TEST(ResourceManagerLifecycle, ContextKeepsNativeBridgeUntilAdmittedFactoryRetires) {
    BridgeContextHarness h;
    ASSERT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), 87);

    int bridgeValue = -1;
    LoadGate gate;
    h.manager->GetResourceLoader()->RegisterResourceFactory(std::make_shared<GatedBlobFactory>(gate, bridgeValue),
                                                            RESOURCE_FORMAT_BINARY, "Blob",
                                                            static_cast<uint32_t>(Ship::ResourceType::Blob), 0);
    auto active = h.manager->LoadResourceAsync(kBase);
    ASSERT_TRUE(gate.WaitUntilEntered());
    auto pending = h.manager->LoadResourceAsync(kAlias);
    auto releaseAfterClose = std::async(std::launch::async, [&] {
        const auto cancelled = pending.wait_for(kLifecycleTimeout);
        gate.Release();
        return cancelled;
    });
    std::weak_ptr<Ship::ResourceManager> weakManager = h.manager;
    h.manager.reset();
    h.context.reset(); // The owning thread does all Context teardown.
    EXPECT_EQ(releaseAfterClose.get(), std::future_status::ready);
    ASSERT_EQ(pending.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(pending.get(), nullptr);
    EXPECT_EQ(MetaAliasHarness::PayloadOf(active.get()), "native context");
    EXPECT_EQ(bridgeValue, 87);
    EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), -1);
    EXPECT_TRUE(weakManager.expired());
}

TEST(ResourceManagerLifecycle, ExternalPurgeCompletesFuturesAndReleasesInputsOutsidePoolLock) {
    MetaAliasHarness h;
    auto executor = h.threadPool->Get();
    h.threadPool->Pause();
    auto sentinel = std::make_shared<std::promise<void>>();
    auto sentinelRan = sentinel->get_future();
    auto inputReleased = std::make_shared<std::promise<void>>();
    auto released = inputReleased->get_future();
    auto input = std::make_shared<CallbackArchive>([executor, sentinel, inputReleased] {
        // BS holds the same task mutex in detach_task and purge.
        executor->detach_task([sentinel] { sentinel->set_value(); });
        inputReleased->set_value();
    });
    auto single = h.manager->LoadResourceAsync({ kBase, 0, input });
    auto multiple = h.manager->LoadResourcesAsync({ { "*" }, {}, 0, input });
    input.reset();
    executor->purge();
    ASSERT_EQ(single.wait_for(0s), std::future_status::ready);
    ASSERT_EQ(multiple.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(single.get(), nullptr);
    EXPECT_EQ(multiple.get(), nullptr);
    ASSERT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(sentinelRan.wait_for(0s), std::future_status::timeout);
    h.threadPool->Unpause();
    ASSERT_EQ(sentinelRan.wait_for(kLifecycleTimeout), std::future_status::ready);
    auto keepRunning = std::make_shared<Ship::Blob>();
    h.manager->CacheExternalResource(kBase, keepRunning);
    EXPECT_EQ(h.manager->LoadResource(kBase), keepRunning);
}

TEST(ResourceManagerLifecycle, JobIdCollisionDoesNotReplacePendingPayload) {
    MetaAliasHarness h;
    auto executor = h.threadPool->Get();
    h.threadPool->Pause();

    auto firstReleased = std::make_shared<std::promise<void>>();
    auto released = firstReleased->get_future();
    auto firstInput =
        std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [firstReleased](auto* data) {
            delete data;
            firstReleased->set_value();
        });
    std::weak_ptr<Ship::ResourceInitData> firstOwner = firstInput;
    auto first = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(firstInput));
    ASSERT_EQ(executor->get_tasks_queued(), 1u);

    Ship::ResourceManagerLifecycleProbe::ReuseNextJobId(*h.manager, 0);
    auto collision = h.manager->LoadResourceAsync(kBase, true);
    ASSERT_EQ(collision.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(collision.get(), nullptr);
    EXPECT_EQ(first.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(executor->get_tasks_queued(), 1u);
    EXPECT_FALSE(firstOwner.expired());

    EXPECT_TRUE(h.manager->Shutdown());
    ASSERT_EQ(first.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(first.get(), nullptr);
    ASSERT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(firstOwner.expired());
}

TEST(ResourceManagerLifecycle, ShutdownFromPurgeCallbackRetiresBlockedSubmission) {
    for (bool throughAccessor : { false, true }) {
        MetaAliasHarness h;
        auto executor = h.threadPool->Get();
        h.threadPool->Pause();
        LoadGate purgeCallback;
        LoadGate purgeRetired;
        std::promise<bool> retired;
        auto callbackDone = retired.get_future();
        auto deleted = std::make_shared<std::promise<void>>();
        auto inputReleased = deleted->get_future();
        auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [deleted](auto* data) {
            delete data;
            deleted->set_value();
        });
        std::weak_ptr<Ship::ResourceInitData> inputOwner = input;
        auto unrelated = std::shared_ptr<void>(nullptr, [&](void*) {
            // This destructor is called while BS holds its task mutex.
            purgeCallback.Hold();
            retired.set_value(h.manager->Shutdown());
            purgeRetired.Hold();
        });
        executor->detach_task([unrelated] {});
        unrelated.reset();
        auto purge = std::async(std::launch::async, [&] { executor->purge(); });
        ASSERT_TRUE(purgeCallback.WaitUntilEntered());
        auto submit = std::async(std::launch::async, [&, input = std::move(input)]() mutable {
            if (throughAccessor) {
                input.reset();
                return h.manager->GetResourceSize(kBase.c_str()) == 0;
            }
            return h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input)).get() == nullptr;
        });
        // Observe the registered job while the unrelated destructor still owns the
        // BS mutex. Insertion cannot return until this callback has returned.
        const bool registered = Ship::ResourceManagerLifecycleProbe::WaitForPendingJob(*h.manager, kLifecycleTimeout);
        purgeCallback.Release();
        EXPECT_TRUE(registered);
        ASSERT_EQ(callbackDone.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_TRUE(callbackDone.get());
        EXPECT_TRUE(purgeRetired.WaitUntilEntered());
        EXPECT_EQ(inputReleased.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_TRUE(inputOwner.expired());
        purgeRetired.Release();
        ASSERT_EQ(purge.wait_for(kLifecycleTimeout), std::future_status::ready);
        purge.get();
        ASSERT_EQ(submit.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_TRUE(submit.get());
        EXPECT_TRUE(executor->is_paused());
        auto sentinel = executor->submit_task([] { return 42; }, BS::pr::lowest);
        h.threadPool->Unpause();
        ASSERT_EQ(sentinel.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_EQ(sentinel.get(), 42);
    }
}

TEST(ResourceManagerLifecycle, NestedAsyncLoadDoesNotBlockTheOuterAccessorDuringPurge) {
    BridgeContextHarness h;
    auto executor = h.pool->Get();
    h.pool->Pause();
    LoadGate purgeCallback;
    auto unrelated = std::shared_ptr<void>(nullptr, [&](void*) {
        purgeCallback.Hold();
        EXPECT_TRUE(h.manager->Shutdown());
    });
    executor->detach_task([unrelated] {});
    unrelated.reset();
    auto purge = std::async(std::launch::async, [&] { executor->purge(); });
    ASSERT_TRUE(purgeCallback.WaitUntilEntered());

    LoadGate accessorReturning;
    auto resource = std::make_shared<SizeCallbackResource>([&] {
        auto nested = h.manager->LoadResourceAsync(kBase);
        EXPECT_EQ(nested.get(), nullptr);
        accessorReturning.Hold();
        EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), 87);
        return 17u;
    });
    auto read = std::async(std::launch::async, [&] { return h.manager->GetResourceSize(resource); });
    const bool registered = Ship::ResourceManagerLifecycleProbe::WaitForPendingJob(*h.manager, kLifecycleTimeout);
    purgeCallback.Release();
    EXPECT_TRUE(registered);
    ASSERT_TRUE(accessorReturning.WaitUntilEntered());

    auto release = std::async(std::launch::async, [&] {
        const bool waiting =
            Ship::ResourceManagerLifecycleProbe::WaitForBlockingShutdown(*h.manager, kLifecycleTimeout, 2);
        accessorReturning.Release();
        return waiting;
    });
    // The owning thread should wait alongside the purge callback before clearing its bridge.
    h.context.reset();
    EXPECT_TRUE(release.get());
    EXPECT_EQ(read.get(), 17u);
    ASSERT_EQ(purge.wait_for(kLifecycleTimeout), std::future_status::ready);
    purge.get();
    EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), -1);
}

TEST(ResourceManagerLifecycle, NestedAsyncLoadRunsOnTheExecutorAfterTheAccessorReturns) {
    MetaAliasHarness h;
    h.Mount("nested", { { kBase, HeaderedBlob("nested payload") } });
    h.threadPool->Pause();
    std::shared_future<std::shared_ptr<Ship::IResource>> nested;
    auto resource = std::make_shared<SizeCallbackResource>([&] {
        nested = h.manager->LoadResourceAsync(kBase, true);
        return 19u;
    });
    EXPECT_EQ(h.manager->GetResourceSize(resource), 19u);
    ASSERT_TRUE(nested.valid());
    EXPECT_EQ(nested.wait_for(0s), std::future_status::timeout);
    h.threadPool->Unpause();
    ASSERT_EQ(nested.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(MetaAliasHarness::PayloadOf(nested.get()), "nested payload");
}

TEST(ResourceManagerLifecycle, FailedNestedSubmissionLaunchCancelsAndReleasesTheAccessor) {
    BridgeContextHarness h;
    h.pool->Pause();
    sSubmissionLaunches = 0;
    Ship::ThreadPoolSubmissionProbe::SetLauncher(*h.pool, FailSubmissionLaunch);
    auto reclaimed = std::make_shared<std::promise<void>>();
    auto released = reclaimed->get_future();
    auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [reclaimed](auto* data) {
        delete data;
        reclaimed->set_value();
    });
    std::weak_ptr<Ship::ResourceInitData> inputOwner = input;
    LoadGate accessorReturning;
    auto resource = std::make_shared<SizeCallbackResource>([&, input = std::move(input)]() mutable {
        auto failed = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input));
        const auto ready = failed.wait_for(0s);
        EXPECT_EQ(ready, std::future_status::ready);
        if (ready == std::future_status::ready) {
            EXPECT_EQ(failed.get(), nullptr);
        }
        accessorReturning.Hold();
        EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), 87);
        return 23u;
    });
    auto read = std::async(std::launch::async, [&] { return h.manager->GetResourceSize(resource); });
    ASSERT_TRUE(accessorReturning.WaitUntilEntered());
    EXPECT_EQ(sSubmissionLaunches, 1u);
    EXPECT_EQ(h.pool->Get()->get_tasks_queued(), 0u);
    EXPECT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(inputOwner.expired());
    auto release = std::async(std::launch::async, [&] {
        const bool waiting =
            Ship::ResourceManagerLifecycleProbe::WaitForBlockingShutdown(*h.manager, kLifecycleTimeout);
        accessorReturning.Release();
        return waiting;
    });
    h.context.reset();
    EXPECT_TRUE(release.get());
    EXPECT_EQ(read.get(), 23u);
    EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), -1);
}

TEST(ResourceManagerLifecycle, NestedSubmissionBurstsReuseOneWorkerAndKeepBsQueueSemantics) {
    MetaAliasHarness h;
    h.threadPool->Pause();
    auto executor = h.threadPool->Get();
    sSubmissionLaunches = 0;
    Ship::ThreadPoolSubmissionProbe::SetLauncher(*h.threadPool, CountSubmissionLaunch);
    constexpr size_t burst = 32;
    std::vector<std::shared_future<std::shared_ptr<Ship::IResource>>> purged;
    std::vector<std::weak_ptr<Ship::ResourceInitData>> metadata;
    auto reclaimed = std::make_shared<std::promise<void>>();
    auto released = reclaimed->get_future();
    auto remaining = std::make_shared<std::atomic<size_t>>(burst);
    auto submitForPurge = std::make_shared<SizeCallbackResource>([&] {
        for (size_t i = 0; i < burst; ++i) {
            auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(),
                                                                 [remaining, reclaimed](auto* data) {
                                                                     delete data;
                                                                     if (remaining->fetch_sub(1) == 1) {
                                                                         reclaimed->set_value();
                                                                     }
                                                                 });
            metadata.emplace_back(input);
            purged.push_back(h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input)));
        }
        return burst;
    });
    EXPECT_EQ(h.manager->GetResourceSize(submitForPurge), burst);
    ASSERT_TRUE(WaitForQueuedTickets(*executor, burst));
    EXPECT_EQ(sSubmissionLaunches, 1u);
    executor->purge();
    EXPECT_EQ(executor->get_tasks_queued(), 0u);
    for (const auto& future : purged) {
        ASSERT_EQ(future.wait_for(0s), std::future_status::ready);
        EXPECT_EQ(future.get(), nullptr);
    }
    ASSERT_EQ(released.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(std::all_of(metadata.begin(), metadata.end(), [](const auto& entry) { return entry.expired(); }));

    std::unordered_map<std::string, std::string> files;
    std::vector<std::string> paths;
    for (size_t i = 0; i < burst; ++i) {
        paths.push_back(std::string(i % 2 == 0 ? "nested/low/" : "nested/high/") + std::to_string(i) + ".bin");
        files.emplace(paths.back(), HeaderedBlob("scheduled"));
    }
    auto archive = std::make_shared<PriorityRecordingArchive>(files, executor.get());
    h.Mount(archive);
    std::vector<std::shared_future<std::shared_ptr<Ship::IResource>>> loaded;
    auto submitForPriority = std::make_shared<SizeCallbackResource>([&] {
        for (size_t i = 0; i < burst; ++i) {
            loaded.push_back(h.manager->LoadResourceAsync(paths[i], true, i % 2 == 0 ? BS::pr::low : BS::pr::high));
        }
        return burst;
    });
    EXPECT_EQ(h.manager->GetResourceSize(submitForPriority), burst);
    ASSERT_TRUE(WaitForQueuedTickets(*executor, burst));
    EXPECT_EQ(sSubmissionLaunches, 1u);
    h.threadPool->Unpause();
    for (const auto& future : loaded) {
        ASSERT_EQ(future.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_EQ(MetaAliasHarness::PayloadOf(future.get()), "scheduled");
    }
    std::vector<BS::priority_t> expected(burst / 2, BS::pr::high);
    expected.resize(burst, BS::pr::low);
    EXPECT_EQ(archive->Priorities, expected);
    EXPECT_EQ(executor->get_tasks_queued(), 0u);
}

#if GTEST_HAS_DEATH_TEST
TEST(ResourceManagerLifecycleDeathTest, ProcessExitToleratesLiveInsertionWorkerOwners) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            auto pool = std::make_shared<Ship::ThreadPool>(1);
            auto manager = std::make_shared<Ship::ResourceManager>(pool);
            std::shared_future<std::shared_ptr<Ship::IResource>> lookup;
            auto nested = std::make_shared<SizeCallbackResource>([&] {
                lookup = manager->LoadResourceAsync("missing-process-exit-probe", true);
                return 7u;
            });
            if (manager->GetResourceSize(nested) != 7 || !lookup.valid() ||
                lookup.wait_for(kLifecycleTimeout) != std::future_status::ready || lookup.get() ||
                !manager->Shutdown()) {
                std::_Exit(2);
            }
            auto sentinel = pool->Get()->submit_task([] { return 17; });
            if (sentinel.wait_for(kLifecycleTimeout) != std::future_status::ready || sentinel.get() != 17) {
                std::_Exit(3);
            }
            std::exit(0);
        },
        testing::ExitedWithCode(0), "");
}
#endif

TEST(ResourceManagerLifecycle, ShutdownDuringPurgeDoesNotWaitForQueuedInputDisposal) {
    MetaAliasHarness h;
    auto executor = h.threadPool->Get();
    h.threadPool->Pause();

    LoadGate disposal;
    std::promise<void> enqueuing;
    auto enqueueEntered = enqueuing.get_future();
    std::promise<void> reclaimed;
    auto disposalDone = reclaimed.get_future();
    std::promise<int> sentinel;
    auto sentinelResult = sentinel.get_future();
    auto earlier = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
        disposal.Hold();
        enqueuing.set_value();
        executor->detach_task([&] { sentinel.set_value(42); });
        delete data;
        reclaimed.set_value();
    });
    auto first = h.manager->LoadResourceAsync(kAlias, true, BS::pr::normal, std::move(earlier));
    executor->purge();
    ASSERT_EQ(first.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(first.get(), nullptr);
    ASSERT_TRUE(disposal.WaitUntilEntered());

    LoadGate purgeCallback;
    std::promise<bool> closed;
    auto managerRetired = closed.get_future();
    auto unrelated = std::shared_ptr<void>(nullptr, [&](void*) {
        purgeCallback.Hold();
        closed.set_value(h.manager->Shutdown());
    });
    executor->detach_task([unrelated] {});
    unrelated.reset();
    auto purge = std::async(std::launch::async, [&] { executor->purge(); });
    ASSERT_TRUE(purgeCallback.WaitUntilEntered());

    std::promise<void> cancelledInputReleased;
    auto secondRelease = cancelledInputReleased.get_future();
    auto pending = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
        delete data;
        cancelledInputReleased.set_value();
    });
    auto submit = std::async(std::launch::async, [&, pending = std::move(pending)]() mutable {
        return h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(pending)).get();
    });
    const bool registered = Ship::ResourceManagerLifecycleProbe::WaitForPendingJob(*h.manager, kLifecycleTimeout);
    disposal.Release();
    const auto attempt = enqueueEntered.wait_for(kLifecycleTimeout);
    EXPECT_EQ(disposalDone.wait_for(0s), std::future_status::timeout);
    purgeCallback.Release();

    EXPECT_TRUE(registered);
    EXPECT_EQ(attempt, std::future_status::ready);
    ASSERT_EQ(managerRetired.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(managerRetired.get());
    ASSERT_EQ(purge.wait_for(kLifecycleTimeout), std::future_status::ready);
    purge.get();
    ASSERT_EQ(submit.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(submit.get(), nullptr);
    ASSERT_EQ(disposalDone.wait_for(kLifecycleTimeout), std::future_status::ready);
    ASSERT_EQ(secondRelease.wait_for(kLifecycleTimeout), std::future_status::ready);
    h.threadPool->Unpause();
    ASSERT_EQ(sentinelResult.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_EQ(sentinelResult.get(), 42);
}

TEST(ResourceManagerLifecycle, FolderConstructedBeforeManagerInitUsesLiveVersions) {
    const uint32_t version = 0x1234ABCD;
    std::string versionBytes(1, static_cast<char>(Ship::Endianness::Native));
    versionBytes.append(reinterpret_cast<const char*>(&version), sizeof(version));
    LusTest::TempDirectoryArchive base({ { "version", versionBytes } });
    LusTest::TempDirectoryArchive files({ { "version", versionBytes }, { kBase, "versioned" } });
    auto manager = std::make_shared<Ship::ResourceManager>(std::make_shared<Ship::ThreadPool>(1));
    auto folder = std::make_shared<Ship::FolderArchive>(files.GetPath().string(), manager);
    ASSERT_EQ(manager->GetArchiveManager(), nullptr);
    manager->Init({ { "archivePaths", std::vector<std::string>{ base.GetPath().string() } },
                    { "validHashes", std::vector<uint32_t>{ version } } });
    folder->Load();
    ASSERT_TRUE(folder->IsInitialized());
    EXPECT_EQ(folder->GetGameVersion(), version);
    ASSERT_NE(manager->GetArchiveManager()->AddArchive(folder), nullptr);
    auto result = folder->LoadFile(CRC64(kBase.c_str()));
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(std::string(result->Buffer->begin(), result->Buffer->end()), "versioned");
}

TEST(ResourceManagerLifecycle, ContextKeepsNativeBridgeUntilVirtualAccessorsRetire) {
    for (bool sizeByName : { true, false }) {
        BridgeContextHarness h;
        int value = -1;
        LoadGate gate;
        h.manager->GetResourceLoader()->RegisterResourceFactory(std::make_shared<GatedAccessorFactory>(gate, value),
                                                                RESOURCE_FORMAT_BINARY, "Blob",
                                                                static_cast<uint32_t>(Ship::ResourceType::Blob), 0);
        auto read = std::async(std::launch::async, [manager = h.manager, sizeByName] {
            if (sizeByName) {
                return manager->GetResourceSize(kBase.c_str()) == sizeof(GatedAccessorResource::sData);
            }
            return manager->GetResourceRawPointer(CRC64(kBase.c_str())) == &GatedAccessorResource::sData;
        });
        ASSERT_TRUE(gate.WaitUntilEntered());
        auto released = std::async(std::launch::async, [manager = h.manager, &gate] {
            const bool waiting =
                Ship::ResourceManagerLifecycleProbe::WaitForBlockingShutdown(*manager, kLifecycleTimeout);
            gate.Release();
            return waiting;
        });
        h.manager.reset();
        h.context.reset();
        EXPECT_TRUE(released.get());
        EXPECT_TRUE(read.get());
        EXPECT_EQ(value, 87);
        EXPECT_EQ(CVarGetInteger("Lifecycle.BridgeWitness", -1), -1);
    }
}

TEST(ResourceManagerLifecycle, ContextWaitsForDeferredDisposalBeforeLoggerShutdown) {
    for (bool purge : { false, true }) {
        BridgeContextHarness h;
        auto originalLogger = spdlog::default_logger();
        auto logger = std::make_shared<Ship::Logger>("Lifecycle", (h.files.GetPath() / "unused.log").string());
        h.context->GetChildren().Add(logger);
        logger.reset();

        h.pool->Pause();
        auto executor = h.pool->Get();
        std::promise<void> disposalEntered;
        auto entered = disposalEntered.get_future();
        std::promise<void> releaseDisposal;
        auto release = releaseDisposal.get_future().share();
        bool disposedWithLogger = false;
        auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
            disposalEntered.set_value();
            release.wait();
            disposedWithLogger = spdlog::default_logger() != nullptr;
            delete data;
        });
        auto cancelled = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input));
        ASSERT_EQ(executor->get_tasks_queued(), 1u);
        if (purge) {
            executor->purge();
        } else {
            // Public shutdown preserves its non-waiting contract even though
            // Context teardown must fence this manager's payload later.
            EXPECT_TRUE(h.manager->Shutdown());
        }
        ASSERT_EQ(cancelled.wait_for(0s), std::future_status::ready);
        EXPECT_EQ(cancelled.get(), nullptr);
        ASSERT_EQ(entered.wait_for(kLifecycleTimeout), std::future_status::ready);

        auto teardown = std::async(std::launch::async, [context = std::move(h.context)]() mutable { context.reset(); });
        ASSERT_TRUE(Ship::ResourceManagerLifecycleProbe::WaitForDisposalFence(*h.manager, kLifecycleTimeout));
        EXPECT_EQ(teardown.wait_for(0s), std::future_status::timeout);
        releaseDisposal.set_value();
        ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
        teardown.get();
        EXPECT_TRUE(disposedWithLogger);
        EXPECT_EQ(spdlog::default_logger(), nullptr);
        spdlog::set_default_logger(std::move(originalLogger));
    }
}

TEST(ResourceManagerLifecycle, DisposalLaneAcceptsNestedPurgeWhileContextWaits) {
    BridgeContextHarness h;
    h.pool->Pause();
    auto executor = h.pool->Get();

    std::promise<void> firstEntered;
    auto entered = firstEntered.get_future();
    std::promise<void> purgeSecond;
    auto purge = purgeSecond.get_future().share();
    std::promise<void> firstPurgedSecond;
    auto purged = firstPurgedSecond.get_future();
    std::promise<void> releaseFirst;
    auto release = releaseFirst.get_future().share();
    auto firstInput = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
        firstEntered.set_value();
        purge.wait();
        executor->purge();
        firstPurgedSecond.set_value();
        release.wait();
        delete data;
    });
    auto first = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(firstInput));
    ASSERT_EQ(executor->get_tasks_queued(), 1u);
    executor->purge();
    ASSERT_EQ(entered.wait_for(kLifecycleTimeout), std::future_status::ready);

    std::promise<void> secondDisposed;
    auto disposed = secondDisposed.get_future();
    auto secondInput = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
        delete data;
        secondDisposed.set_value();
    });
    auto second = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(secondInput));
    ASSERT_EQ(executor->get_tasks_queued(), 1u);
    purgeSecond.set_value();
    ASSERT_EQ(purged.wait_for(kLifecycleTimeout), std::future_status::ready);
    ASSERT_EQ(first.wait_for(0s), std::future_status::ready);
    ASSERT_EQ(second.wait_for(0s), std::future_status::ready);

    auto teardown = std::async(std::launch::async, [context = std::move(h.context)]() mutable { context.reset(); });
    ASSERT_TRUE(Ship::ResourceManagerLifecycleProbe::WaitForDisposalFence(*h.manager, kLifecycleTimeout));
    EXPECT_EQ(teardown.wait_for(0s), std::future_status::timeout);
    releaseFirst.set_value();
    ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
    teardown.get();
    ASSERT_EQ(disposed.wait_for(0s), std::future_status::ready);
}

TEST(ResourceManagerLifecycle, ContextDisposalIsIndependentAcrossManagers) {
    for (bool purgeIndependentManager : { false, true }) {
        BridgeContextHarness a;
        MetaAliasHarness b;
        a.pool->Pause();
        b.threadPool->Pause();

        std::promise<void> releaseB;
        auto bRelease = releaseB.get_future().share();
        std::promise<void> enteredB;
        auto bEntered = enteredB.get_future();
        auto bInput = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&, bRelease](auto* data) {
            enteredB.set_value();
            bRelease.wait();
            delete data;
        });
        auto bCancelled = b.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(bInput));
        ASSERT_EQ(b.threadPool->Get()->get_tasks_queued(), 1u);
        if (purgeIndependentManager) {
            b.threadPool->Get()->purge();
        } else {
            EXPECT_TRUE(b.manager->Shutdown());
        }
        ASSERT_EQ(bCancelled.wait_for(0s), std::future_status::ready);
        EXPECT_EQ(bCancelled.get(), nullptr);
        ASSERT_EQ(bEntered.wait_for(kLifecycleTimeout), std::future_status::ready);

        std::promise<void> disposedA;
        auto aDisposed = disposedA.get_future();
        auto aInput = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
            delete data;
            disposedA.set_value();
        });
        auto aCancelled = a.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(aInput));
        ASSERT_EQ(a.pool->Get()->get_tasks_queued(), 1u);

        auto teardownA =
            std::async(std::launch::async, [context = std::move(a.context)]() mutable { context.reset(); });
        ASSERT_EQ(teardownA.wait_for(kLifecycleTimeout), std::future_status::ready);
        teardownA.get();
        ASSERT_EQ(aDisposed.wait_for(0s), std::future_status::ready);
        ASSERT_EQ(aCancelled.wait_for(0s), std::future_status::ready);
        EXPECT_EQ(aCancelled.get(), nullptr);

        releaseB.set_value();
    }
}

TEST(ResourceManagerLifecycle, ContextWaitsForEveryOwnedResourceManager) {
    BridgeContextHarness h;
    auto originalLogger = spdlog::default_logger();
    auto logger = std::make_shared<Ship::Logger>("Lifecycle", (h.files.GetPath() / "unused.log").string());
    h.context->GetChildren().Add(logger);
    logger.reset();

    auto secondPool = std::make_shared<Ship::ThreadPool>(1);
    auto secondManager = std::make_shared<Ship::ResourceManager>(secondPool);
    h.context->GetChildren().Add(secondManager);
    auto managers = h.context->GetChildren().Get<Ship::ResourceManager>();
    ASSERT_EQ(managers->size(), 2u);
    EXPECT_EQ(managers->front(), h.manager);
    EXPECT_EQ(managers->back(), secondManager);
    managers.reset();
    secondPool->Pause();

    std::promise<void> disposalEntered;
    auto entered = disposalEntered.get_future();
    std::promise<void> releaseDisposal;
    auto release = releaseDisposal.get_future().share();
    bool disposedWithLogger = false;
    auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
        disposalEntered.set_value();
        release.wait();
        disposedWithLogger = spdlog::default_logger() != nullptr;
        delete data;
    });
    auto cancelled = secondManager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input));
    ASSERT_EQ(secondPool->Get()->get_tasks_queued(), 1u);
    secondManager.reset();

    auto teardown = std::async(std::launch::async, [context = std::move(h.context)]() mutable { context.reset(); });
    ASSERT_EQ(entered.wait_for(kLifecycleTimeout), std::future_status::ready);
    ASSERT_EQ(cancelled.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(cancelled.get(), nullptr);
    EXPECT_EQ(teardown.wait_for(0s), std::future_status::timeout);
    releaseDisposal.set_value();
    ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
    teardown.get();
    EXPECT_TRUE(disposedWithLogger);
    EXPECT_EQ(spdlog::default_logger(), nullptr);
    spdlog::set_default_logger(std::move(originalLogger));
}

TEST(ResourceManagerLifecycle, ContextCancelsEveryOwnedManagerBeforeDraining) {
    for (bool waiterFirst : { true, false }) {
        auto originalLogger = spdlog::default_logger();
        LusTest::TempDirectoryArchive files;
        auto context = std::make_shared<Ship::Context>("cross-manager fixture", "cross-manager");
        context->SetContext(context);
        auto logger = std::make_shared<Ship::Logger>(waiterFirst ? "WaiterFirst" : "ProviderFirst",
                                                     (files.GetPath() / "cross-manager.log").string());
        context->GetChildren().Add(logger);
        logger->Init();

        auto waiterManager = std::make_shared<Ship::ResourceManager>();
        auto providerPool = std::make_shared<Ship::ThreadPool>(1);
        auto providerManager = std::make_shared<Ship::ResourceManager>(providerPool);
        context->GetChildren().Add(waiterFirst ? waiterManager : providerManager);
        context->GetChildren().Add(waiterFirst ? providerManager : waiterManager);
        providerPool->Pause();
        auto expectedDefault = logger->Get();

        auto pending = providerManager->LoadResourceAsync("queued-in-provider", true);
        ASSERT_EQ(providerPool->Get()->get_tasks_queued(), 1u);
        std::promise<void> accessorEntered;
        auto entered = accessorEntered.get_future();
        bool accessorSawLogger = false;
        auto waiter = std::make_shared<SizeCallbackResource>([&] {
            accessorEntered.set_value();
            const bool cancelled = pending.get() == nullptr;
            accessorSawLogger = spdlog::default_logger() == expectedDefault;
            return cancelled ? 23u : 0u;
        });
        auto accessor =
            std::async(std::launch::async, [&] { return waiterManager->GetResourceSize(std::move(waiter)); });
        const bool didEnter = entered.wait_for(kLifecycleTimeout) == std::future_status::ready;
        if (!didEnter) {
            providerManager->Shutdown();
        }
        ASSERT_TRUE(didEnter);

        logger.reset();
        auto teardown = std::async(std::launch::async, [context = std::move(context)]() mutable { context.reset(); });
        const bool completedWithoutRescue = teardown.wait_for(500ms) == std::future_status::ready;
        if (!completedWithoutRescue) {
            EXPECT_TRUE(providerManager->Shutdown());
        }
        ASSERT_EQ(accessor.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_EQ(accessor.get(), 23u);
        EXPECT_TRUE(accessorSawLogger);
        ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
        teardown.get();
        EXPECT_TRUE(completedWithoutRescue);
        auto canary = std::make_shared<SizeCallbackResource>([] { return 17u; });
        EXPECT_EQ(waiterManager->GetResourceSize(canary), 0u);
        EXPECT_EQ(providerManager->GetResourceSize(canary), 0u);
        EXPECT_EQ(spdlog::default_logger(), nullptr);
        spdlog::set_default_logger(std::move(originalLogger));
    }
}

TEST(ResourceManagerLifecycle, ContextClosesAllManagersBeforeFinalizingTheirCaches) {
    for (bool firstA : { true, false }) {
        auto originalLogger = spdlog::default_logger();
        LusTest::TempDirectoryArchive files;
        auto context = std::make_shared<Ship::Context>("cache-order fixture", "cache-order");
        context->SetContext(context);
        auto logger = std::make_shared<Ship::Logger>(firstA ? "CacheAFirst" : "CacheBFirst",
                                                     (files.GetPath() / "cache-order.log").string());
        context->GetChildren().Add(logger);
        logger->Init();

        auto poolA = std::make_shared<Ship::ThreadPool>(1);
        auto poolB = std::make_shared<Ship::ThreadPool>(1);
        auto managerA = std::make_shared<Ship::ResourceManager>(poolA);
        auto managerB = std::make_shared<Ship::ResourceManager>(poolB);
        context->GetChildren().Add(firstA ? managerA : managerB);
        context->GetChildren().Add(firstA ? managerB : managerA);
        poolA->Pause();
        poolB->Pause();
        auto pendingA = managerA->LoadResourceAsync("queued-a", true);
        auto pendingB = managerB->LoadResourceAsync("queued-b", true);
        ASSERT_EQ(poolA->Get()->get_tasks_queued(), 1u);
        ASSERT_EQ(poolB->Get()->get_tasks_queued(), 1u);

        auto canary = std::make_shared<SizeCallbackResource>([] { return 17u; });
        bool aSawBClosed = false;
        bool bSawAClosed = false;
        auto cachedA = std::make_shared<ReentrantResource>([&] {
            aSawBClosed = managerB->GetResourceSize(canary) == 0 &&
                          pendingB.wait_for(0s) == std::future_status::ready && pendingB.get() == nullptr;
        });
        auto cachedB = std::make_shared<ReentrantResource>([&] {
            bSawAClosed = managerA->GetResourceSize(canary) == 0 &&
                          pendingA.wait_for(0s) == std::future_status::ready && pendingA.get() == nullptr;
        });
        Ship::ResourceManagerLifecycleProbe::SeedCache(*managerA, "cached-a", cachedA);
        Ship::ResourceManagerLifecycleProbe::SeedCache(*managerB, "cached-b", cachedB);
        cachedA.reset();
        cachedB.reset();
        logger.reset();

        auto teardown = std::async(std::launch::async, [context = std::move(context)]() mutable { context.reset(); });
        ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
        teardown.get();
        EXPECT_TRUE(aSawBClosed);
        EXPECT_TRUE(bSawAClosed);
        EXPECT_EQ(spdlog::default_logger(), nullptr);
        spdlog::set_default_logger(std::move(originalLogger));
    }
}

TEST(ResourceManagerLifecycle, ContextRetainsEveryLoggerThroughDeferredDisposal) {
    for (size_t loggerCount : { 1u, 2u }) {
        auto originalLogger = spdlog::default_logger();
        BridgeContextHarness h;
        std::vector<std::weak_ptr<Ship::Logger>> loggerOwners;
        std::shared_ptr<Ship::Logger> initializedLogger;
        for (size_t index = 0; index < loggerCount; ++index) {
            auto logger = std::make_shared<Ship::Logger>(
                "LifecycleLogger" + std::to_string(loggerCount) + "-" + std::to_string(index),
                (h.files.GetPath() / ("logger-" + std::to_string(index) + ".log")).string());
            h.context->GetChildren().Add(logger);
            loggerOwners.emplace_back(logger);
            if (index + 1 == loggerCount) {
                logger->Init();
                initializedLogger = logger;
            }
        }
        auto expectedDefault = initializedLogger->Get();
        ASSERT_EQ(spdlog::default_logger(), expectedDefault);
        initializedLogger.reset();

        std::promise<void> childrenRemoved;
        auto removed = childrenRemoved.get_future();
        auto removalWitness = std::make_shared<DestructionCallbackComponent>([&] { childrenRemoved.set_value(); });
        h.context->GetChildren().Add(removalWitness);
        removalWitness.reset();

        h.pool->Pause();
        std::promise<void> disposalEntered;
        auto entered = disposalEntered.get_future();
        std::promise<void> releaseDisposal;
        auto release = releaseDisposal.get_future().share();
        bool disposalSawExpectedLogger = false;
        auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
            disposalEntered.set_value();
            release.wait();
            disposalSawExpectedLogger = spdlog::default_logger() == expectedDefault;
            delete data;
        });
        auto cancelled = h.manager->LoadResourceAsync(kBase, true, BS::pr::normal, std::move(input));
        ASSERT_EQ(h.pool->Get()->get_tasks_queued(), 1u);

        auto teardown = std::async(std::launch::async, [context = std::move(h.context)]() mutable { context.reset(); });
        ASSERT_EQ(entered.wait_for(kLifecycleTimeout), std::future_status::ready);
        ASSERT_EQ(cancelled.wait_for(0s), std::future_status::ready);
        EXPECT_EQ(cancelled.get(), nullptr);
        ASSERT_EQ(removed.wait_for(kLifecycleTimeout), std::future_status::ready);
        EXPECT_EQ(teardown.wait_for(0s), std::future_status::timeout);
        EXPECT_EQ(spdlog::default_logger(), expectedDefault);
        for (const auto& owner : loggerOwners) {
            EXPECT_FALSE(owner.expired());
        }

        releaseDisposal.set_value();
        ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
        teardown.get();
        EXPECT_TRUE(disposalSawExpectedLogger);
        for (const auto& owner : loggerOwners) {
            EXPECT_TRUE(owner.expired());
        }
        EXPECT_EQ(spdlog::default_logger(), nullptr);
        spdlog::set_default_logger(std::move(originalLogger));
    }
}

TEST(ResourceManagerLifecycle, ContextDoesNotHalfClaimAnUnavailableManagerSet) {
    auto context = std::make_shared<Ship::Context>("atomic context claim", "atomic-context-claim");
    context->SetContext(context);
    auto poolA = std::make_shared<Ship::ThreadPool>(1);
    auto poolC = std::make_shared<Ship::ThreadPool>(1);
    auto managerA = std::make_shared<Ship::ResourceManager>(poolA);
    auto managerB = std::make_shared<Ship::ResourceManager>();
    auto managerC = std::make_shared<Ship::ResourceManager>(poolC);
    context->GetChildren().Add(managerA);
    context->GetChildren().Add(managerB);
    context->GetChildren().Add(managerC);
    poolA->Pause();
    poolC->Pause();
    auto pendingA = managerA->LoadResourceAsync("atomic-a", true);
    auto pendingC = managerC->LoadResourceAsync("atomic-c", true);
    ASSERT_EQ(poolA->Get()->get_tasks_queued(), 1u);
    ASSERT_EQ(poolC->Get()->get_tasks_queued(), 1u);

    auto gate = Ship::ResourceManagerLifecycleProbe::LockLifecycle(*managerB);
    auto teardown = std::async(std::launch::async, [context = std::move(context)]() mutable { context.reset(); });
    EXPECT_EQ(teardown.wait_for(200ms), std::future_status::timeout);
    EXPECT_EQ(pendingA.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(pendingC.wait_for(0s), std::future_status::timeout);
    gate.unlock();

    ASSERT_EQ(teardown.wait_for(kLifecycleTimeout), std::future_status::ready);
    teardown.get();
    ASSERT_EQ(pendingA.wait_for(0s), std::future_status::ready);
    ASSERT_EQ(pendingC.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(pendingA.get(), nullptr);
    EXPECT_EQ(pendingC.get(), nullptr);
}

TEST(ResourceManagerLifecycle, ContextBatchDefersConcurrentAndReentrantDrain) {
    for (bool reentrant : { false, true }) {
        auto poolA = std::make_shared<Ship::ThreadPool>(1);
        auto poolC = std::make_shared<Ship::ThreadPool>(1);
        auto managerA = std::make_shared<Ship::ResourceManager>(poolA);
        auto managerC = std::make_shared<Ship::ResourceManager>(poolC);
        poolA->Pause();
        poolC->Pause();

        std::promise<bool> laneShutdownResult;
        auto laneReturned = laneShutdownResult.get_future();
        auto input = std::shared_ptr<Ship::ResourceInitData>(new Ship::ResourceInitData(), [&](auto* data) {
            if (reentrant) {
                laneShutdownResult.set_value(managerA->Shutdown());
            }
            delete data;
        });
        auto pendingA = managerA->LoadResourceAsync("batch-a", true, BS::pr::normal, std::move(input));
        auto pendingC = managerC->LoadResourceAsync("batch-c", true);
        ASSERT_EQ(poolA->Get()->get_tasks_queued(), 1u);
        ASSERT_EQ(poolC->Get()->get_tasks_queued(), 1u);

        auto canary = std::make_shared<SizeCallbackResource>([] { return 17u; });
        std::promise<std::pair<size_t, bool>> finalizerObservation;
        auto observed = finalizerObservation.get_future();
        auto cached = std::make_shared<ReentrantResource>([&] {
            finalizerObservation.set_value(
                { managerC->GetResourceSize(canary),
                  pendingC.wait_for(0s) == std::future_status::ready && pendingC.get() == nullptr });
        });
        Ship::ResourceManagerLifecycleProbe::SeedCache(*managerA, "batch-cached-a", cached);
        cached.reset();

        auto batch = Ship::ResourceManagerLifecycleProbe::ClaimContextShutdown({ managerA, managerC });
        Ship::ResourceManagerLifecycleProbe::CloseAdmissionAndCancelQueued(*managerA);
        const bool aReady = pendingA.wait_for(kLifecycleTimeout) == std::future_status::ready;
        EXPECT_TRUE(aReady);
        if (aReady) {
            EXPECT_EQ(pendingA.get(), nullptr);
        }

        std::future<bool> externalShutdown;
        if (reentrant) {
            const bool laneReady = laneReturned.wait_for(kLifecycleTimeout) == std::future_status::ready;
            EXPECT_TRUE(laneReady);
            if (laneReady) {
                EXPECT_FALSE(laneReturned.get());
            }
        } else {
            externalShutdown = std::async(std::launch::async, [&] { return managerA->Shutdown(); });
            EXPECT_EQ(externalShutdown.wait_for(200ms), std::future_status::timeout);
        }
        EXPECT_EQ(observed.wait_for(0s), std::future_status::timeout);
        EXPECT_EQ(managerC->GetResourceSize(canary), 17u);
        EXPECT_EQ(pendingC.wait_for(0s), std::future_status::timeout);

        Ship::ResourceManagerLifecycleProbe::CloseAdmissionAndCancelQueued(*managerC);
        const bool cReady = pendingC.wait_for(kLifecycleTimeout) == std::future_status::ready;
        EXPECT_TRUE(cReady);
        if (cReady) {
            EXPECT_EQ(pendingC.get(), nullptr);
        }
        EXPECT_EQ(observed.wait_for(0s), std::future_status::timeout);
        batch.Release();

        if (reentrant) {
            EXPECT_TRUE(managerA->Shutdown());
        } else {
            ASSERT_EQ(externalShutdown.wait_for(kLifecycleTimeout), std::future_status::ready);
            EXPECT_TRUE(externalShutdown.get());
        }
        EXPECT_TRUE(managerC->Shutdown());
        ASSERT_EQ(observed.wait_for(kLifecycleTimeout), std::future_status::ready);
        const auto [peerSize, peerReadyNull] = observed.get();
        EXPECT_EQ(peerSize, 0u);
        EXPECT_TRUE(peerReadyNull);
    }
}

TEST(ResourceManagerLifecycle, OverlappingContextBatchesReleaseOnTheLastReservation) {
    auto manager = std::make_shared<Ship::ResourceManager>();
    std::atomic<size_t> finalizations = 0;
    auto cached = std::make_shared<ReentrantResource>([&] { ++finalizations; });
    Ship::ResourceManagerLifecycleProbe::SeedCache(*manager, "overlapping-cached", cached);
    cached.reset();

    auto first = Ship::ResourceManagerLifecycleProbe::ClaimContextShutdown({ manager });
    auto second = Ship::ResourceManagerLifecycleProbe::ClaimContextShutdown({ manager });
    Ship::ResourceManagerLifecycleProbe::CloseAdmissionAndCancelQueued(*manager);
    auto shutdown = std::async(std::launch::async, [&] { return manager->Shutdown(); });
    EXPECT_EQ(shutdown.wait_for(200ms), std::future_status::timeout);
    first.Release();
    EXPECT_EQ(shutdown.wait_for(200ms), std::future_status::timeout);
    EXPECT_EQ(finalizations.load(), 0u);
    second.Release();
    ASSERT_EQ(shutdown.wait_for(kLifecycleTimeout), std::future_status::ready);
    EXPECT_TRUE(shutdown.get());
    EXPECT_EQ(finalizations.load(), 1u);
}

#ifdef ENABLE_SCRIPTING
TEST(ResourceManagerLifecycle, ContextReleasesScriptLoaderBeforeLogger) {
    BridgeContextHarness h;
    auto originalLogger = spdlog::default_logger();
    auto logger = std::make_shared<Ship::Logger>("Lifecycle", (h.files.GetPath() / "unused.log").string());
    h.context->GetChildren().Add(logger);
    logger.reset();
    auto scripts = std::make_shared<Ship::ScriptLoader>(std::unordered_map<std::string, std::string>{}, 1, "",
                                                        std::vector<std::string>{}, std::vector<std::string>{},
                                                        std::vector<std::string>{}, h.manager);
    h.context->GetChildren().Add(scripts);
    scripts.reset();
    bool closedWithLogger = false;
    auto retained = std::make_shared<CallbackArchive>([&] { closedWithLogger = spdlog::default_logger() != nullptr; });
    retained->Load();
    ASSERT_NE(h.manager->GetArchiveManager()->AddArchive(retained), nullptr);
    retained.reset();
    std::weak_ptr<Ship::ResourceManager> manager = h.manager;
    h.manager.reset();
    h.context.reset();
    EXPECT_TRUE(manager.expired());
    EXPECT_TRUE(closedWithLogger);
    EXPECT_EQ(spdlog::default_logger(), nullptr);
    spdlog::set_default_logger(std::move(originalLogger));
}
#endif

#if defined(INCLUDE_MPQ_SUPPORT) && defined(__linux__)
namespace {
constexpr char kMpqPayload[] = "real StormLib payload";
constexpr char kMpqEntry[] = "data.bin";

bool WriteMpqFixture(const std::filesystem::path& archivePath) {
    auto input = archivePath.parent_path() / "input.bin";
    std::ofstream(input, std::ios::binary) << kMpqPayload;
    HANDLE handle = nullptr;
    if (!SFileCreateArchive(archivePath.c_str(), MPQ_CREATE_LISTFILE, 4, &handle)) {
        return false;
    }
    const bool added = SFileAddFileEx(handle, input.c_str(), kMpqEntry, 0, 0, 0);
    return SFileCloseArchive(handle) && added;
}

size_t OpenMpqDescriptors(const std::filesystem::path& archivePath) {
    size_t count = 0;
    for (const auto& fd : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code ec;
        count += std::filesystem::equivalent(fd.path(), archivePath, ec);
    }
    return count;
}

std::string MpqFileContents(const std::shared_ptr<Ship::File>& file) {
    return file ? std::string(file->Buffer->begin(), file->Buffer->end()) : "<no MPQ file>";
}
} // namespace

TEST(ResourceManagerLifecycle, RetainedMpqMountClosesOnLastRelease) {
    LusTest::TempDirectoryArchive files;
    auto path = files.GetPath() / "mount.otr";
    ASSERT_TRUE(WriteMpqFixture(path));
    auto manager = std::make_shared<Ship::ResourceManager>(std::make_shared<Ship::ThreadPool>(1));
    manager->Init({ { "archivePaths", std::vector<std::string>{ path.string() } } });
    auto mount = std::dynamic_pointer_cast<Ship::OtrArchive>(manager->GetArchiveManager()->GetArchives()->at(0));
    ASSERT_NE(mount, nullptr);
    EXPECT_EQ(MpqFileContents(manager->LoadFileProcess(std::string(kMpqEntry))), kMpqPayload);
    ASSERT_GT(OpenMpqDescriptors(path), 0u);
    manager.reset();
    EXPECT_TRUE(mount->IsInitialized());
    EXPECT_EQ(MpqFileContents(mount->LoadFile(CRC64(kMpqEntry))), kMpqPayload);
    EXPECT_GT(OpenMpqDescriptors(path), 0u);
    mount.reset();
    EXPECT_EQ(OpenMpqDescriptors(path), 0u);
}

TEST(ResourceManagerLifecycle, SharedMpqMountSurvivesFirstInventoryTeardown) {
    LusTest::TempDirectoryArchive files;
    auto path = files.GetPath() / "shared.otr";
    ASSERT_TRUE(WriteMpqFixture(path));
    auto first = std::make_shared<Ship::ResourceManager>(std::make_shared<Ship::ThreadPool>(1));
    first->Init({ { "archivePaths", std::vector<std::string>{ path.string() } } });
    auto mount = std::dynamic_pointer_cast<Ship::OtrArchive>(first->GetArchiveManager()->GetArchives()->at(0));
    ASSERT_NE(mount, nullptr);
    MetaAliasHarness second;
    ASSERT_EQ(second.manager->GetArchiveManager()->AddArchive(mount), mount);
    mount.reset();
    const auto hash = CRC64(kMpqEntry);
    EXPECT_EQ(MpqFileContents(first->LoadFileProcess(hash)), kMpqPayload);
    EXPECT_EQ(MpqFileContents(second.manager->LoadFileProcess(hash)), kMpqPayload);
    ASSERT_GT(OpenMpqDescriptors(path), 0u);
    first.reset();
    EXPECT_TRUE(second.manager->GetArchiveManager()->HasFile(hash));
    EXPECT_EQ(MpqFileContents(second.manager->LoadFileProcess(hash)), kMpqPayload);
    EXPECT_GT(OpenMpqDescriptors(path), 0u);
    second.manager.reset();
    EXPECT_EQ(OpenMpqDescriptors(path), 0u);
}
#endif

TEST(ResourcePublication, AnOldMissKeepsTheReplacementCached) {
    MetaAliasHarness h;
    const std::string path = "alt/texture.bin";
    auto archive = std::make_shared<GatedFileArchive>(path, HeaderedBlob("archive"), true);
    h.Mount(archive);
    auto entered = archive->Entered();
    auto load = h.manager->LoadResourceAsync(path, true);
    const auto status = entered.wait_for(std::chrono::seconds(3));
    auto replacement = std::make_shared<Ship::Blob>();
    h.manager->CacheExternalResource(path, replacement);
    archive->Release();

    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(load.get(), replacement);
    EXPECT_EQ(h.manager->GetCachedResource(path, true), replacement);
}

TEST(ResourcePublication, UnloadCancelsAnInFlightLoad) {
    MetaAliasHarness h;
    const std::string path = "alt/texture.bin";
    auto archive = std::make_shared<GatedFileArchive>(path, HeaderedBlob("archive"), false);
    h.Mount(archive);
    auto entered = archive->Entered();
    auto load = h.manager->LoadResourceAsync(path, true);
    const auto status = entered.wait_for(std::chrono::seconds(3));
    EXPECT_EQ(h.manager->UnloadResource(path), 0u);
    archive->Release();

    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(load.get(), nullptr);
    EXPECT_EQ(h.manager->GetCachedResource(path, true), nullptr);
    EXPECT_EQ(h.manager->UnloadResource(path), 0u);
    EXPECT_EQ(MetaAliasHarness::PayloadOf(h.manager->LoadResource(path, true)), "archive");
}

TEST(ResourcePublication, UnloadingADifferentOwnerDoesNotCancelTheLoad) {
    MetaAliasHarness h;
    const std::string path = "alt/texture.bin";
    auto archive = std::make_shared<GatedFileArchive>(path, HeaderedBlob("archive"), false);
    h.Mount(archive);
    auto entered = archive->Entered();
    auto load = h.manager->LoadResourceAsync(path, true);
    const auto status = entered.wait_for(std::chrono::seconds(3));
    EXPECT_EQ(h.manager->UnloadResource(Ship::ResourceIdentifier(path, 42, nullptr)), 0u);
    archive->Release();

    ASSERT_EQ(status, std::future_status::ready);
    const auto loaded = load.get();
    EXPECT_EQ(MetaAliasHarness::PayloadOf(loaded), "archive");
    EXPECT_EQ(h.manager->GetCachedResource(path, true), loaded);
}

TEST(ResourcePublication, FactoryMetadataChangesKeepTheOriginalCacheKey) {
    MetaAliasHarness h;
    h.Mount("renaming", { { kBase, BareBlob("archive") } });
    const auto type = static_cast<uint32_t>(Ship::ResourceType::Blob);
    ASSERT_TRUE(h.manager->GetResourceLoader()->RegisterResourceFactory(std::make_shared<RenamingBlobFactory>(),
                                                                        RESOURCE_FORMAT_BINARY, "Blob", type, 1));
    auto initData = std::make_shared<Ship::ResourceInitData>();
    initData->Identifier = Ship::ResourceIdentifier(kBase, 42, nullptr);
    initData->ByteOrder = Ship::Endianness::Native;
    initData->Type = type;
    initData->ResourceVersion = 1;
    initData->Format = RESOURCE_FORMAT_BINARY;
    const auto original = initData->Identifier;

    const auto loaded = h.manager->LoadResourceProcess(initData->Identifier, true, initData);
    EXPECT_EQ(MetaAliasHarness::PayloadOf(loaded), "archive");
    EXPECT_EQ(initData->Identifier.GetPath(), kAlias);
    EXPECT_EQ(h.manager->GetCachedResource(original, true), loaded);
    EXPECT_EQ(h.manager->GetCachedResource(initData->Identifier, true), nullptr);
}
