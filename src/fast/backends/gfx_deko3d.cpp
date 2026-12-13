// Fast3D rendering backend on deko3d. See include/fast/backends/gfx_deko3d.h for the overview.
//
// Layout of this file:
//   1. small utilities (hash, debug callback, image tile-size fix)
//   2. GPU memory: linear rings (commands, uploads), an image heap with deferred frees, code heap
//   3. the shader compiler service (uam on its own thread with a big stack, DKSH cache on SD)
//   4. GfxRenderingAPIDeko3d::Impl: device, frames, textures, framebuffers, shaders, draws
//   5. the ImGui renderer
//   6. the GfxRenderingAPI entry points, forwarding to Impl
#ifdef __SWITCH__
#include "fast/backends/gfx_deko3d.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>

#include <switch.h>
#include <unistd.h>
#include <imgui.h>
#include <prism/processor.h>
#include <spdlog/spdlog.h>
#include <uam_api.h>

#include "fast/interpreter.h"
#include "fast/lus_gbi.h"
#include "ship/core/Context.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/resource/ResourceManager.h"
#include "ship/resource/factory/ShaderFactory.h"
#include "ship/resource/type/Shader.h"
#include "ship/port/switch/SwitchImpl.h"

namespace Fast {
// Shared with the OpenGL backend (gfx_opengl.cpp): builds the colour-combiner expressions. The GLSL
// names it emits (vInputN, texValN, texel, noise helpers) are the same in the deko3d template.
prism::ContextTypes* append_formula(prism::ContextTypes* _, prism::ContextTypes* a_arg, prism::ContextTypes* a_single,
                                    prism::ContextTypes* a_mult, prism::ContextTypes* a_mix,
                                    prism::ContextTypes* a_with_alpha, prism::ContextTypes* a_only_alpha,
                                    prism::ContextTypes* a_alpha, prism::ContextTypes* a_first_cycle);
const char* gfx_get_shader(int16_t id);
} // namespace Fast

// Bring-up trace: straight to stderr (nxlink), only for the first frames
static int gDkTraceFrames = 0; // set > 0 to trace the first frames
#define DKTRACE(...)                                   \
    do {                                               \
        if (gDkTraceFrames > 0) {                      \
            fprintf(stderr, "[dktrace] " __VA_ARGS__); \
            fputc('\n', stderr);                       \
        }                                              \
    } while (0)

namespace Fast {
namespace {

// ---------------------------------------------------------------------------------------------
// 1. Utilities
// ---------------------------------------------------------------------------------------------

constexpr uint32_t kDefaultFrameSlots = 2;
constexpr uint32_t kMaxFrameSlots = 3;
constexpr uint32_t kImmediateCmdMemSize = 256 * 1024;
constexpr uint32_t kCmdMemSize = 4 * 1024 * 1024;
constexpr uint32_t kCmdMemExtraChunk = 1 * 1024 * 1024;
constexpr uint32_t kUploadRingSize = 48 * 1024 * 1024;
constexpr uint32_t kWideUploadRingSize = 64 * 1024 * 1024;
constexpr uint32_t kFrameUniformBytes = DK_UNIFORM_BUF_ALIGNMENT * 2;
constexpr uint32_t kPreparedVertexAtlasSize = 16 * 1024 * 1024;
constexpr size_t kPreparedVertexAtlasEntries = 512;
constexpr size_t kPreparedVertexBoundaryLimit = 1024;
constexpr uint32_t kImageHeapBlockSize = 64 * 1024 * 1024;
constexpr uint32_t kCodeHeapSize = 32 * 1024 * 1024;
constexpr uint32_t kReadbackSize = 8 * 1024 * 1024;
constexpr uint32_t kMaxImageDescriptors = 8192;
constexpr uint32_t kMaxTextureSize = 16384;
constexpr uint32_t kNumSamplers = 33; // 2 filters x 4 wrap S x 4 wrap T, + the ImGui sampler
constexpr uint32_t kImGuiSampler = 32;
constexpr uint32_t kSwapchainImages = 3;
// DKSH cache key: bump when the template conventions, uam or its patches change
constexpr const char* kShaderCacheTag = "soh-dk1/uam1.1.0-p7";
// Temporary: shader debug visualisation for the texture investigation
constexpr int kDkDebugMode = 0;

uint64_t Fnv1a64(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ULL) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

uint32_t AlignUp(uint32_t v, uint32_t a) {
    return (v + a - 1) & ~(a - 1);
}

struct HashPairU64 {
    size_t operator()(const std::pair<uint64_t, uint64_t>& p) const {
        return std::hash<uint64_t>{}(p.first * 0x9E3779B97F4A7C15ULL ^ p.second);
    }
};

void DkDebugCallback(void* userData, const char* context, DkResult result, const char* message) {
    // Release libdeko3d aborts on errors before calling us; the debug library calls us first.
    fprintf(stderr, "[deko3d] %s (result %d): %s\n", context ? context : "?", (int)result, message ? message : "");
    SPDLOG_CRITICAL("deko3d: {} (result {}): {}", context ? context : "?", (int)result, message ? message : "");
    spdlog::default_logger()->flush();
    if (result != DkResult_Success) {
        svcSleepThread(1000000000ULL); // let the log reach the SD card / host before deko3d aborts
    }
}

// deko3d 0.5.0 bug: for an image whose level 0 has 6-8 rows of 8-row GOBs, the layout and the
// descriptor disagree about the tile height. Force the shrunk tile size the hardware will use.
// (Workaround documented by the SwitchWakerHD port.)
void ImageTileSizeFix(DkImageLayoutMaker& m, uint32_t rows) {
    if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo)) {
        return;
    }
    if (m.type != DkImageType_2D) {
        return;
    }
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) {
        shrunk--;
    }
    if (shrunk == tile) {
        return;
    }
    m.flags |= DkImageFlags_CustomTileSize;
    m.tileSize = (DkTileSize)shrunk;
}

// ---------------------------------------------------------------------------------------------
// 2. GPU memory
// ---------------------------------------------------------------------------------------------

struct MemRing {
    DkMemBlock block = nullptr;
    uint8_t* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;
    uint32_t offset = 0;

    void Create(DkDevice dev, uint32_t sz, uint32_t flags) {
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, AlignUp(sz, DK_MEMBLOCK_ALIGNMENT));
        m.flags = flags;
        block = dkMemBlockCreate(&m);
        cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(block));
        gpu = dkMemBlockGetGpuAddr(block);
        size = sz;
        offset = 0;
    }
    void Destroy() {
        if (block) {
            dkMemBlockDestroy(block);
            block = nullptr;
        }
    }
    // Returns the offset, or UINT32_MAX when full
    uint32_t Alloc(uint32_t sz, uint32_t align) {
        uint32_t off = AlignUp(offset, align);
        if (off + sz > size) {
            return UINT32_MAX;
        }
        offset = off + sz;
        return off;
    }
};

// A draw may contain live packed data around a reusable body. The three spans
// describe the bytes explicitly, so neither path can read unfilled vertices.
struct VertexPacket {
    std::span<const std::byte> prefix, body, suffix;

    size_t Size() const {
        return prefix.size() + body.size() + suffix.size();
    }

    void CopyTo(uint8_t* destination) const {
        if (!prefix.empty()) {
            memcpy(destination, prefix.data(), prefix.size());
        }
        if (!body.empty()) {
            memcpy(destination + prefix.size(), body.data(), body.size());
        }
        if (!suffix.empty()) {
            memcpy(destination + prefix.size() + body.size(), suffix.data(), suffix.size());
        }
    }
};

class PreparedVertexAtlas {
  public:
    void Init(DkDevice device) {
        mMemory.Create(device, kPreparedVertexAtlasSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    }

    // Only called after all GPU submissions using this block have retired.
    void Destroy() {
        mPackets.clear();
        mMemory.Destroy();
    }

    bool FindOrInsert(const std::shared_ptr<const std::vector<float>>& owner, const VertexPacket& packet,
                      uint32_t stride, DkGpuAddr& gpu) {
        const size_t bytes = packet.Size();
        const size_t boundaryBytes = packet.prefix.size() + packet.suffix.size();
        if (!mMemory.block || packet.body.size() < boundaryBytes || boundaryBytes > kPreparedVertexBoundaryLimit) {
            return false;
        }

        const auto [first, end] = mPackets.equal_range(owner.get());
        size_t versions = 0;
        for (auto it = first; it != end; ++it, ++versions) {
            const auto& resident = it->second;
            if (resident.bytes == bytes && resident.prefixBytes == packet.prefix.size() && resident.stride == stride &&
                (packet.prefix.empty() ||
                 memcmp(resident.boundaries.data(), packet.prefix.data(), packet.prefix.size()) == 0) &&
                (packet.suffix.empty() || memcmp(resident.boundaries.data() + resident.prefixBytes,
                                                 packet.suffix.data(), packet.suffix.size()) == 0)) {
                gpu = mMemory.gpu + resident.offset;
                SPDLOG_DEBUG("deko3d: reused prepared vertex packet at {}, {} bytes", resident.offset, bytes);
                return true;
            }
        }
        if (versions >= 2 || mPackets.size() >= kPreparedVertexAtlasEntries || bytes > mMemory.size) {
            return false;
        }

        // Append in separate pages. Recorded and submitted draws can keep every
        // previous address, even across command-list splits and slot reuse.
        const uint32_t offset = mMemory.Alloc(static_cast<uint32_t>(bytes), DK_MEMBLOCK_ALIGNMENT);
        if (offset == UINT32_MAX) {
            return false;
        }
        Entry entry{ owner, offset, bytes, packet.prefix.size(), stride, {} };
        entry.boundaries.reserve(boundaryBytes);
        entry.boundaries.insert(entry.boundaries.end(), packet.prefix.begin(), packet.prefix.end());
        entry.boundaries.insert(entry.boundaries.end(), packet.suffix.begin(), packet.suffix.end());
        packet.CopyTo(mMemory.cpu + offset);
        mPackets.emplace(owner.get(), std::move(entry));
        gpu = mMemory.gpu + offset;
        SPDLOG_DEBUG("deko3d: cached prepared vertex packet at {}, {} bytes", offset, bytes);
        return true;
    }

  private:
    struct Entry {
        // Keeping the owner alive prevents pointer reuse from aliasing old GPU bytes.
        std::shared_ptr<const std::vector<float>> owner;
        uint32_t offset;
        size_t bytes;
        size_t prefixBytes;
        uint32_t stride;
        std::vector<std::byte> boundaries;
    };

    MemRing mMemory;
    std::unordered_multimap<const std::vector<float>*, Entry> mPackets;
};

struct ImageAlloc {
    int32_t block = -1;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool Valid() const {
        return block >= 0;
    }
};

// First-fit sub-allocator over big image memory blocks.
struct ImageHeap {
    struct Block {
        DkMemBlock mem;
        std::vector<std::pair<uint32_t, uint32_t>> freeList; // offset, size (sorted by offset)
    };
    DkDevice dev = nullptr;
    std::vector<Block> blocks;

    ImageAlloc Alloc(uint32_t size, uint32_t align) {
        size = AlignUp(size, align);
        for (int32_t bi = 0; bi < (int32_t)blocks.size(); bi++) {
            auto& fl = blocks[bi].freeList;
            for (size_t i = 0; i < fl.size(); i++) {
                uint32_t start = AlignUp(fl[i].first, align);
                uint32_t pad = start - fl[i].first;
                if (fl[i].second >= pad + size) {
                    uint32_t end = start + size;
                    uint32_t freeEnd = fl[i].first + fl[i].second;
                    std::vector<std::pair<uint32_t, uint32_t>> repl;
                    if (pad) {
                        repl.push_back({ fl[i].first, pad });
                    }
                    if (freeEnd > end) {
                        repl.push_back({ end, freeEnd - end });
                    }
                    fl.erase(fl.begin() + i);
                    fl.insert(fl.begin() + i, repl.begin(), repl.end());
                    return { bi, start, size };
                }
            }
        }
        uint32_t blockSize = std::max(kImageHeapBlockSize, AlignUp(size, DK_MEMBLOCK_ALIGNMENT));
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, blockSize);
        m.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        Block b;
        b.mem = dkMemBlockCreate(&m);
        b.freeList.push_back({ size, blockSize - size });
        blocks.push_back(std::move(b));
        SPDLOG_INFO("deko3d: image heap grew to {} blocks", blocks.size());
        return { (int32_t)blocks.size() - 1, 0, size };
    }

    void Free(const ImageAlloc& a) {
        if (!a.Valid()) {
            return;
        }
        auto& fl = blocks[a.block].freeList;
        auto it = std::lower_bound(fl.begin(), fl.end(), std::make_pair(a.offset, 0u));
        it = fl.insert(it, { a.offset, a.size });
        // merge with next
        auto next = it + 1;
        if (next != fl.end() && it->first + it->second == next->first) {
            it->second += next->second;
            fl.erase(next);
        }
        // merge with previous
        if (it != fl.begin()) {
            auto prev = it - 1;
            if (prev->first + prev->second == it->first) {
                prev->second += it->second;
                fl.erase(it);
            }
        }
    }

    DkMemBlock Mem(const ImageAlloc& a) const {
        return blocks[a.block].mem;
    }
};

// ---------------------------------------------------------------------------------------------
// 3. Shader compiler service
// ---------------------------------------------------------------------------------------------

struct DkshHeader {
    uint32_t magic;
    uint32_t headerSize;
    uint32_t controlSize;
    uint32_t codeSize;
    uint32_t programOffset;
    uint32_t programCount;
};

// The single-stage UAM output contains one 64-byte program record.
// These are the fields needed to bounds-check its references into the code block.
struct DkshProgramPrefix {
    uint32_t type;
    uint32_t entryPoint;
    uint32_t registerCount;
    uint32_t constBufferOffset;
    uint32_t constBufferSize;
};

constexpr uint32_t kDkshMagic = 0x48534B44;
constexpr uint32_t kDkshProgramSize = 64;
constexpr uint32_t kDkshMaxCodeSize = kCodeHeapSize - DK_SHADER_CODE_UNUSABLE_SIZE;
constexpr uint32_t kDkshMaxFileSize = kDkshMaxCodeSize + DK_SHADER_CODE_ALIGNMENT;
// The two fixed ImGui programs survive explicit Fast3D cache clears.
constexpr uint32_t kImGuiShaderCodeReserve = 64 * 1024;
constexpr uint32_t kFast3dShaderCodeLimit = kDkshMaxCodeSize - kImGuiShaderCodeReserve;
static_assert(kFast3dShaderCodeLimit % DK_SHADER_CODE_ALIGNMENT == 0);
static_assert(sizeof(DkshHeader) == 24 && sizeof(DkshProgramPrefix) == 20);

std::optional<DkshHeader> ParseDksh(std::span<const uint8_t> data, uam::Stage stage) {
    if (data.size() < sizeof(DkshHeader)) {
        return std::nullopt;
    }
    DkshHeader header;
    memcpy(&header, data.data(), sizeof(header));
    // UAM rounds its one header and program record to one aligned control block.
    if (header.magic != kDkshMagic || header.headerSize != sizeof(header) ||
        header.controlSize != DK_SHADER_CODE_ALIGNMENT || header.controlSize > data.size() || header.codeSize == 0 ||
        header.codeSize > kDkshMaxCodeSize || header.codeSize % DK_SHADER_CODE_ALIGNMENT != 0 ||
        header.codeSize != data.size() - header.controlSize || header.programCount != 1 ||
        header.programOffset < header.headerSize || header.programOffset % alignof(uint32_t) != 0 ||
        header.programOffset > header.controlSize - kDkshProgramSize) {
        return std::nullopt;
    }

    DkshProgramPrefix program;
    memcpy(&program, data.data() + header.programOffset, sizeof(program));
    const uint32_t expectedType = stage == uam::Stage::Vertex ? 0 : 1;
    // Graphics code needs an NVIDIA shader header (80 bytes) and at least one instruction.
    constexpr uint32_t minProgramSize = 80 + sizeof(uint64_t);
    if (program.type != expectedType || program.entryPoint >= header.codeSize || program.entryPoint % 16 != 0 ||
        minProgramSize > header.codeSize - program.entryPoint || program.registerCount < 4 ||
        program.registerCount > 255 || program.constBufferOffset > header.codeSize ||
        program.constBufferOffset % DK_SHADER_CODE_ALIGNMENT != 0 ||
        program.constBufferSize > header.codeSize - program.constBufferOffset) {
        return std::nullopt;
    }
    return header;
}

// An empty value represents an existing malformed file. An absent value means
// that opening or reading the entry failed; it must not be removed as invalid.
std::optional<std::vector<uint8_t>> ReadCachedDksh(const std::string& path, uam::Stage stage) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(stream.tellg());
    if (size < 0) {
        return std::nullopt;
    }
    if (size < static_cast<std::streamoff>(sizeof(DkshHeader)) || size > kDkshMaxFileSize) {
        return std::vector<uint8_t>{};
    }
    std::vector<uint8_t> data(static_cast<size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(data.data()), size)) {
        return std::nullopt;
    }
    if (!ParseDksh(data, stage)) {
        return std::vector<uint8_t>{};
    }
    return data;
}

bool InstallCachedDksh(const std::string& path, std::span<const uint8_t> data, uam::Stage stage) {
    if (!ParseDksh(data, stage)) {
        return false;
    }
    std::string temporary = path + ".tmp.XXXXXX";
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return false;
    }

    bool written = false;
    if (auto* stream = fdopen(fd, "wb")) {
        const bool complete = fwrite(data.data(), 1, data.size(), stream) == data.size();
        const bool closed = fclose(stream) == 0;
        written = complete && closed;
    } else {
        close(fd);
    }
    if (written) {
        if (rename(temporary.c_str(), path.c_str()) == 0) {
            return true;
        }
        // Horizon's filesystem can reject renames over an existing path.
        // Remove only a file we can read and positively reject. The completed
        // temporary still enters the cache through a same-directory rename.
        if (errno == EEXIST) {
            auto existing = ReadCachedDksh(path, stage);
            if (existing && !existing->empty()) {
                unlink(temporary.c_str());
                return true;
            }
            if (existing && unlink(path.c_str()) == 0 && rename(temporary.c_str(), path.c_str()) == 0) {
                return true;
            }
        }
    }

    unlink(temporary.c_str());
    return false;
}

// uam is not reentrant and recurses deeply (Mesa's GLSL front end, nv50_ir): it runs on one
// thread with an 8 MB stack. Callers block until their shader is ready; compiled shaders are
// cached on the SD card so each combiner is compiled once per install.
class ShaderCompiler {
  public:
    void Start() {
        mCacheDir = Ship::Context::GetPathRelativeToAppDirectory("cache/dksh");
        std::error_code ec;
        std::filesystem::create_directories(mCacheDir, ec);
        Result rc = threadCreate(&mThread, &ShaderCompiler::ThreadEntry, this, nullptr, 8 * 1024 * 1024, 0x3B, -2);
        if (R_FAILED(rc)) {
            SPDLOG_CRITICAL("deko3d: cannot create the shader compiler thread (0x{:x})", rc);
            return;
        }
        rc = threadStart(&mThread);
        if (R_FAILED(rc)) {
            threadClose(&mThread);
            SPDLOG_CRITICAL("deko3d: cannot start the shader compiler thread (0x{:x})", rc);
            return;
        }
        mStarted = true;
    }

    void Stop() {
        if (!mStarted) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mJob = Job::Stopping;
        }
        mCv.notify_all();
        threadWaitForExit(&mThread);
        threadClose(&mThread);
        mStarted = false;
    }

    // Returns the DKSH bytes for this stage and source, or an empty vector on failure.
    std::vector<uint8_t> Get(uam::Stage stage, const std::string& glsl) {
        const char stageTag = stage == uam::Stage::Vertex ? 'v' : 'f';
        uint64_t key = Fnv1a64(kShaderCacheTag, strlen(kShaderCacheTag));
        key = Fnv1a64(&stageTag, 1, key);
        key = Fnv1a64(glsl.data(), glsl.size(), key);
        char name[32];
        snprintf(name, sizeof(name), "%016llx.dksh", (unsigned long long)key);
        const std::string path = mCacheDir + "/" + name;

        if (auto cached = ReadCachedDksh(path, stage); cached && !cached->empty()) {
            return std::move(*cached);
        }

        if (!mStarted) {
            return {};
        }
        std::unique_lock<std::mutex> lock(mMutex);
        mJobStage = stage;
        mJobSource = &glsl;
        mJob = Job::Queued;
        mCv.notify_all();
        mCv.wait(lock, [this] { return mJob == Job::Done; });
        std::vector<uint8_t> result = std::move(mJobResult);
        mJob = Job::Idle;
        lock.unlock();

        if (result.empty()) {
            return {};
        }
        if (!ParseDksh(result, stage)) {
            SPDLOG_ERROR("deko3d: compiler returned malformed DKSH for {}", name);
            return {};
        }
        if (!InstallCachedDksh(path, result, stage)) {
            SPDLOG_WARN("deko3d: failed to install shader cache entry {}", name);
        }
        return result;
    }

  private:
    static void ThreadEntry(void* arg) {
        static_cast<ShaderCompiler*>(arg)->Run();
    }

    void Run() {
        uam::init(true);
        SPDLOG_INFO("deko3d: uam ready");
        while (true) {
            std::unique_lock<std::mutex> lock(mMutex);
            mCv.wait(lock, [this] { return mJob == Job::Queued || mJob == Job::Stopping; });
            if (mJob == Job::Stopping) {
                lock.unlock();
                uam::shutdown();
                return;
            }
            mJob = Job::Compiling;
            const uam::Stage stage = mJobStage;
            const std::string* src = mJobSource;
            lock.unlock();

            const uint64_t t0 = armGetSystemTick();
            uam::Result r = uam::compile(stage, src->c_str());
            const double ms = armTicksToNs(armGetSystemTick() - t0) / 1e6;
            if (!r.ok) {
                SPDLOG_ERROR("deko3d: shader compile failed ({} ms):\n{}\n--- source ---\n{}", ms, r.log, *src);
            } else {
                SPDLOG_INFO("deko3d: compiled {} shader in {:.1f} ms ({} bytes)",
                            stage == uam::Stage::Vertex ? "vertex" : "fragment", ms, r.dksh.size());
                if (!r.log.empty()) {
                    SPDLOG_WARN("deko3d: uam: {}", r.log);
                }
            }

            lock.lock();
            mJobResult = r.ok ? std::move(r.dksh) : std::vector<uint8_t>();
            mJob = Job::Done;
            mCv.notify_all();
        }
    }

    Thread mThread{};
    bool mStarted = false;
    std::string mCacheDir;
    std::mutex mMutex;
    std::condition_variable mCv;
    // The single job slot (one caller at a time: the render thread).
    //   Idle -> Queued (Get) -> Compiling (worker) -> Done (worker) -> Idle (Get takes the result)
    enum class Job : uint8_t { Idle, Queued, Compiling, Done, Stopping };
    Job mJob = Job::Idle;
    uam::Stage mJobStage = uam::Stage::Vertex;
    const std::string* mJobSource = nullptr;
    std::vector<uint8_t> mJobResult;
};

// ---------------------------------------------------------------------------------------------
// Resource records
// ---------------------------------------------------------------------------------------------

struct ShaderProgramDk {
    uint64_t id0 = 0, id1 = 0;
    uint8_t numInputs = 0;
    bool usedTextures[SHADER_MAX_TEXTURES] = {};
    DkShader vs{}, fs{};
    bool valid = false;
    DkVtxAttribState attribs[16] = {};
    uint32_t numAttribs = 0;
    uint32_t stride = 0;
    bool layoutChecked = true; // false: compare the interpreter's vertex size with the layout
    std::string vsSrc, fsSrc;
};

// A texture slot (index = texture id = image descriptor slot) goes through:
//   free (!allocated) -> allocated, no image -> hasImage (re-uploaded any number of times)
//   -> DeleteTexture: reset to free at once, but the id and the image memory only return to their
//      pools when the frame slot that may still use them comes round again (DeferredFree).
// isFramebuffer slots belong to a FramebufferDk and are never deleted through DeleteTexture.
struct TextureDk {
    bool allocated = false;
    bool hasImage = false;
    DkImage image{};
    ImageAlloc mem;
    uint32_t width = 0, height = 0;
    uint8_t sampler = 0;
    int filtering = FILTER_NONE;
    bool isFramebuffer = false;
    uint64_t lastUseSerial = 0; // barrier epoch in which a draw last sampled it
};

struct FramebufferDk {
    uint32_t width = 0, height = 0;
    bool invertY = false;
    bool hasDepth = false;
    DkImage color{};
    ImageAlloc colorMem;
    bool hasColor = false;
    DkImage depth{};
    ImageAlloc depthMem;
    bool hasDepthImage = false;
    uint32_t texId = 0; // texture slot that samples this framebuffer's colour
};

struct FsParams {
    int32_t frameCount;
    float noiseScale;
    float primDepth;
    float pad0;
    int32_t texSize[4];
    int32_t texFiltering[4];
};
static_assert(sizeof(FsParams) == 48);

struct DeferredFree {
    ImageAlloc mem;
    uint32_t texId = 0; // texture slot to return to the free list (0 = none)
};

struct FrameSlot {
    DkMemBlock cmdMem = nullptr;
    struct CommandBlock {
        DkMemBlock memory;
        uint32_t size;
    };
    std::vector<CommandBlock> extraCmdMem;
    uint32_t extraCmdUsed = 0;
    MemRing upload;
    DkFence fence{};
    bool submitted = false;
    std::vector<DeferredFree> deferred;
};

// Where the renderer is in its frame cycle; decides where commands may go.
//   Idle:      between EndFrame and StartFrame. No command list is open and the previous frame
//              may still be running on the GPU: nothing may be recorded, texture uploads are
//              queued (pendingUploads) and descriptors are written straight to memory.
//   Recording: StartFrame..EndFrame, commands go to the frame slot's list.
//   Immediate: a read-back asked for while Idle, on its own small command list.
//   Idle -> Recording -> Idle;  Idle -> Immediate -> Idle
enum class FramePhase : uint8_t { Idle, Recording, Immediate };

// Barrier owed before the next draw. Ordered: a stronger request replaces a weaker one.
enum class Barrier : uint8_t { None, Fragments, Full };

// ImGui renderer resources. Failed is final: the shaders did not compile and will not next
// frame either, so the UI is skipped instead of retrying every frame.
enum class ImGuiState : uint8_t { Uninitialized, Ready, Failed };

constexpr const char* kImGuiVs = R"(#version 460
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec4 vColor;
layout(std140, binding = 0) uniform ImGuiParams { vec4 uScaleTranslate; };
void main() {
    vUv = aUv;
    vColor = aColor;
    gl_Position = vec4(aPos * uScaleTranslate.xy + uScaleTranslate.zw, 0.0, 1.0);
}
)";

constexpr const char* kImGuiFs = R"(#version 460
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;
layout(binding = 0) uniform sampler2D uTex;
void main() {
    outColor = vColor * texture(uTex, vUv);
}
)";

} // namespace

// ---------------------------------------------------------------------------------------------
// 4. Impl
// ---------------------------------------------------------------------------------------------

struct GfxRenderingAPIDeko3d::Impl {
    Impl(std::shared_ptr<Ship::ConsoleVariable> consoleVariables,
         std::shared_ptr<Ship::ResourceManager> resourceManager)
        : cvars(std::move(consoleVariables)), resources(std::move(resourceManager)) {
    }

    std::shared_ptr<Ship::ConsoleVariable> cvars;
    std::shared_ptr<Ship::ResourceManager> resources;
    // Prism takes a function pointer for includes. Scope this to each expansion.
    static inline thread_local Ship::ResourceManager* shaderResources = nullptr;

    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    DkCmdBuf cmdbuf = nullptr;
    FrameSlot slots[kMaxFrameSlots];
    uint32_t frameSlotCount = kDefaultFrameSlots;
    bool fenceBeforePresent = false;
    bool stagingPrefixEnabled = false;
    bool stagingPrefixSubmitted = false;
    uint32_t frameIndex = 0; // monotonic
    FrameSlot* cur = nullptr;
    FramePhase phase = FramePhase::Idle;
    bool Recording() const {
        return phase == FramePhase::Recording;
    }

    // Uploads asked for between frames (ImGui windows load their images while building the UI,
    // before the renderer opens a frame): kept here and done at the start of the next frame.
    struct PendingUpload {
        uint32_t texId;
        uint32_t width, height;
        std::vector<uint8_t> rgba;
    };
    std::vector<PendingUpload> pendingUploads;

    PreparedVertexAtlas preparedVertexAtlas;
    ImageHeap images;
    MemRing codeHeap;
    MemRing descMem; // image descriptors, then sampler descriptors
    DkGpuAddr imageDescAddr = 0;
    DkGpuAddr samplerDescAddr = 0;
    MemRing readback;
    DkMemBlock immCmdMem = nullptr; // command memory for read-backs outside a frame

    ShaderCompiler compiler;

    // swapchain / framebuffer 0
    DkSwapchain swapchain = nullptr;
    DkImage swapImages[kSwapchainImages]{};
    bool swapImageInitialized[kSwapchainImages]{};
    ImageAlloc swapMem[kSwapchainImages];
    int swapSlot = -1;
    uint32_t swapWidth = 0, swapHeight = 0;
    bool vsync = true;

    std::vector<FramebufferDk> fbs;
    int curFb = 0;

    std::vector<TextureDk> textures; // index = texture id = image descriptor slot
    std::vector<uint32_t> freeTexIds;
    int curTile = 0;
    uint32_t curTexIds[SHADER_MAX_TEXTURES] = {};

    std::unordered_map<std::pair<uint64_t, uint64_t>, ShaderProgramDk, HashPairU64> programs;
    ShaderProgramDk* curProg = nullptr;
    ShaderProgramDk* boundProg = nullptr;

    // per-frame uniform buffers (bound once, updated with push constants)
    DkGpuAddr fsUbo = 0, vsUbo = 0;
    uint8_t* fsUboCpu = nullptr; // CPU view of fsUbo (diagnostics)
    uint8_t* slotFsUboCpu[kMaxFrameSlots] = {};
    int uboDiagFrames = 0;            // > 0: log the fragment UBO after the first frames
    bool dumpedTexturedShader = true; // false: log the first textured shader's source
    FsParams fsParams{};
    bool fsParamsDirty = true;
    float vsYScale = 1.0f, boundVsYScale = 0.0f;
    bool vsUboBound = false;

    // pipeline-ish state
    bool depthTest = false, depthMask = false, decal = false, useAlpha = false;
    int8_t boundDepthState = -1, boundDecal = -1, boundBlend = -1;
    float boundSlopeBias = 0.0f;
    float primDepth = 0.0f;
    int vpX = 0, vpY = 0, vpW = 0, vpH = 0;
    int scX = 0, scY = 0, scW = 0, scH = 0;
    bool viewportDirty = true, scissorDirty = true;
    bool shadersDirty = true, texturesDirty = true;
    DkResHandle boundHandles[SHADER_MAX_TEXTURES] = {};
    bool shaderCodeDirty = false;
    // Copies (texture uploads) run on the copy engine and blits on the 2D engine: a Fragments
    // barrier only waits for 3D work, so their results need a Full barrier before sampling.
    Barrier pendingBarrier = Barrier::None;
    uint64_t barrierEpoch = 1;

    FilteringMode filterMode = FILTER_THREE_POINT;
    bool srgbMode = false;
    int frameCount = 0;
    float noiseScale = 1.0f;

    // ImGui
    ImGuiState imguiState = ImGuiState::Uninitialized;
    uint32_t imguiCodeOffset = kFast3dShaderCodeLimit;
    ShaderProgramDk imguiProg;
    uint32_t imguiFontTex = 0;

    // ------------------------------------------------------------------ setup

    void Init() {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.cbDebug = DkDebugCallback;
        // OpenGL conventions for depth (clip z in -1..1). Window origin upper-left: see the header.
        dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft;
        device = dkDeviceCreate(&dm);

        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, device);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
        queue = dkQueueCreate(&qm);

        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, device);
        cm.userData = this;
        cm.cbAddMem = &Impl::AddCmdMem;
        cmdbuf = dkCmdBufCreate(&cm);

        frameSlotCount =
            cvars->GetInteger("gSettings.Deko3d.ThreeFrameSlots", 0) != 0 ? kMaxFrameSlots : kDefaultFrameSlots;
        fenceBeforePresent = cvars->GetInteger("gSettings.Deko3d.FenceBeforePresent", 0) != 0;
        const bool wideStaging = cvars->GetInteger("gSettings.Deko3d.WideStaging", 0) != 0;
        stagingPrefixEnabled = wideStaging && cvars->GetInteger("gSettings.Deko3d.SubmitStagingPrefix", 0) != 0;
        const uint32_t stagingSize = wideStaging ? kWideUploadRingSize : kUploadRingSize;
        SPDLOG_INFO("deko3d: {} frame slots, {} MiB staging per slot, pre-present fence={}, staging prefix={}",
                    frameSlotCount, stagingSize >> 20, fenceBeforePresent, stagingPrefixEnabled);

        for (uint32_t index = 0; index < frameSlotCount; ++index) {
            auto& s = slots[index];
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, kCmdMemSize);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            s.cmdMem = dkMemBlockCreate(&m);
            s.upload.Create(device, stagingSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        }

        if (cvars->GetInteger("gSettings.Deko3d.PreparedVertexAtlas", 0) != 0) {
            preparedVertexAtlas.Init(device);
        }

        images.dev = device;
        codeHeap.Create(device, kCodeHeapSize,
                        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
        const uint32_t imgDescBytes = kMaxImageDescriptors * sizeof(DkImageDescriptor);
        const uint32_t smpDescBytes = kNumSamplers * sizeof(DkSamplerDescriptor);
        descMem.Create(device, imgDescBytes + smpDescBytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        imageDescAddr = descMem.gpu;
        samplerDescAddr = descMem.gpu + imgDescBytes;
        memset(descMem.cpu, 0, imgDescBytes + smpDescBytes);
        readback.Create(device, kReadbackSize, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuUncached);
        {
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, kImmediateCmdMemSize);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            immCmdMem = dkMemBlockCreate(&m);
        }

        // All sampler states Fast3D can ask for, written once
        auto* smp = reinterpret_cast<DkSamplerDescriptor*>(descMem.cpu + imgDescBytes);
        static const DkWrapMode wraps[4] = { DkWrapMode_Repeat, DkWrapMode_MirroredRepeat, DkWrapMode_ClampToEdge,
                                             DkWrapMode_MirrorClampToEdge };
        for (uint32_t i = 0; i < 32; i++) {
            DkSampler s;
            dkSamplerDefaults(&s);
            const bool linear = (i >> 4) & 1;
            s.minFilter = s.magFilter = linear ? DkFilter_Linear : DkFilter_Nearest;
            s.mipFilter = DkMipFilter_None;
            s.wrapMode[0] = wraps[(i >> 2) & 3];
            s.wrapMode[1] = wraps[i & 3];
            s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[i], &s);
        }
        {
            DkSampler s;
            dkSamplerDefaults(&s);
            s.minFilter = s.magFilter = DkFilter_Linear;
            s.mipFilter = DkMipFilter_None;
            s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[kImGuiSampler], &s);
        }

        // id 0 is "no texture": a real (1x1) image so that a stray binding never reads a garbage
        // descriptor
        textures.resize(1);
        {
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.format = DkImageFormat_RGBA8_Unorm;
            lm.dimensions[0] = 1;
            lm.dimensions[1] = 1;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            TextureDk& t0 = textures[0];
            t0.mem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&t0.image, &layout, images.Mem(t0.mem), t0.mem.offset);
            t0.width = t0.height = 1;
            WriteImageDescriptor(0, t0.image);
            pendingBarrier = Barrier::None;
        }
        fbs.resize(1); // framebuffer 0 = swapchain
        compiler.Start();
        SPDLOG_INFO("deko3d: renderer initialized");
    }

    void Shutdown() {
        compiler.Stop();
        if (!device) {
            return;
        }
        if (queue) {
            if (swapchain) {
                DestroySwapchain();
            } else {
                dkQueueWaitIdle(queue);
            }
        }
        if (cmdbuf) {
            dkCmdBufDestroy(cmdbuf);
        }
        if (queue) {
            dkQueueDestroy(queue);
        }
        for (auto& slot : slots) {
            for (const auto& block : slot.extraCmdMem) {
                dkMemBlockDestroy(block.memory);
            }
            if (slot.cmdMem) {
                dkMemBlockDestroy(slot.cmdMem);
            }
            slot.upload.Destroy();
        }
        if (immCmdMem) {
            dkMemBlockDestroy(immCmdMem);
        }
        for (const auto& block : images.blocks) {
            dkMemBlockDestroy(block.mem);
        }
        preparedVertexAtlas.Destroy();
        codeHeap.Destroy();
        descMem.Destroy();
        readback.Destroy();
        dkDeviceDestroy(device);
        device = nullptr;
    }

    static void AddCmdMem(void* userData, DkCmdBuf cb, size_t minReqSize) {
        auto* self = static_cast<Impl*>(userData);
        FrameSlot* s = self->cur;
        const uint32_t need =
            AlignUp(std::max<uint32_t>(kCmdMemExtraChunk, (uint32_t)minReqSize), DK_MEMBLOCK_ALIGNMENT);
        const size_t index = s->extraCmdUsed++;
        if (index == s->extraCmdMem.size() || s->extraCmdMem[index].size < need) {
            DkMemBlockMaker maker;
            dkMemBlockMakerDefaults(&maker, self->device, need);
            maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            FrameSlot::CommandBlock block{ dkMemBlockCreate(&maker), need };
            if (index == s->extraCmdMem.size()) {
                s->extraCmdMem.push_back(block);
            } else {
                dkMemBlockDestroy(s->extraCmdMem[index].memory);
                s->extraCmdMem[index] = block;
            }
        }
        const auto& block = s->extraCmdMem[index];
        dkCmdBufAddMemory(cb, block.memory, 0, block.size);
    }

    void CheckQueue(const char* where) {
        if (dkQueueIsInErrorState(queue)) {
            SPDLOG_CRITICAL("deko3d: queue in error state before {}", where);
            spdlog::default_logger()->flush();
        }
    }

    // ------------------------------------------------------------------ swapchain

    void DestroySwapchain() {
        if (!swapchain) {
            return;
        }
        dkQueueWaitIdle(queue);
        dkSwapchainDestroy(swapchain);
        swapchain = nullptr;
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            images.Free(swapMem[i]);
            swapMem[i] = {};
        }
    }

    void CreateSwapchain(uint32_t w, uint32_t h) {
        DKTRACE("CreateSwapchain %ux%u", w, h);
        const bool initialSwapchain = !swapchain;
        DestroySwapchain();
        NWindow* win = nwindowGetDefault();
        nwindowSetDimensions(win, w, h);

        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        // No HwCompression: framebuffer 0 can be a blit source (CopyFramebuffer) for the 2D engine
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
        const uint32_t align = dkImageLayoutGetAlignment(&layout);
        DkImage const* ptrs[kSwapchainImages];
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            swapMem[i] = images.Alloc(size, align);
            dkImageInitialize(&swapImages[i], &layout, images.Mem(swapMem[i]), swapMem[i].offset);
            ptrs[i] = &swapImages[i];
            swapImageInitialized[i] = false;
        }
        DkSwapchainMaker sm;
        dkSwapchainMakerDefaults(&sm, device, win, ptrs, kSwapchainImages);
        DKTRACE("dkSwapchainCreate");
        swapchain = dkSwapchainCreate(&sm);
        DKTRACE("swapchain created");
        dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        swapWidth = w;
        swapHeight = h;
        if (initialSwapchain && appletGetFocusState() == AppletFocusState_InFocus) {
            PresentStartupBlack();
        }

        FramebufferDk& fb0 = fbs[0];
        fb0.width = w;
        fb0.height = h;
        fb0.invertY = false;
        if (fb0.hasDepthImage) {
            DeferFree({ fb0.depthMem, 0 });
            fb0.hasDepthImage = false;
        }
        CreateDepthImage(fb0, w, h);
        SPDLOG_INFO("deko3d: swapchain {}x{}", w, h);
    }

    void PresentStartupBlack() {
        CheckQueue("startup black");
        const int slot = dkQueueAcquireImage(queue, swapchain);
        if (slot < 0 || slot >= static_cast<int>(kSwapchainImages)) {
            return;
        }

        dkCmdBufClear(cmdbuf);
        dkCmdBufAddMemory(cmdbuf, immCmdMem, 0, kImmediateCmdMemSize);
        DkImageView color;
        dkImageViewDefaults(&color, &swapImages[slot]);
        dkCmdBufBindRenderTarget(cmdbuf, &color, nullptr);
        const DkScissor full = { 0, 0, swapWidth, swapHeight };
        dkCmdBufSetScissors(cmdbuf, 0, &full, 1);
        dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmdbuf));
        dkQueuePresentImage(queue, swapchain, slot);
        dkQueueFlush(queue);
        // The first regular draw may reuse the command buffer immediately.
        dkQueueWaitIdle(queue);
        swapImageInitialized[slot] = true;
    }

    // ------------------------------------------------------------------ frames

    void BeginCommands() {
        FrameSlot& s = *cur;
        dkCmdBufClear(cmdbuf);
        s.extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, s.cmdMem, 0, kCmdMemSize);

        dkCmdBufBindImageDescriptorSet(cmdbuf, imageDescAddr, kMaxImageDescriptors);
        dkCmdBufBindSamplerDescriptorSet(cmdbuf, samplerDescAddr, kNumSamplers);

        // Uniform buffers for this command list: written whole now, then updated in place with
        // push constants (which keep earlier draws' values intact).
        uint32_t off = s.upload.Alloc(kFrameUniformBytes, DK_UNIFORM_BUF_ALIGNMENT);
        fsUbo = s.upload.gpu + off;
        fsUboCpu = s.upload.cpu + off;
        slotFsUboCpu[cur - slots] = fsUboCpu;
        vsUbo = fsUbo + DK_UNIFORM_BUF_ALIGNMENT;
        memcpy(s.upload.cpu + off, &fsParams, sizeof(fsParams));
        float vsInit[4] = { 1.0f, vsYScale, 1.0f, 1.0f };
        memcpy(s.upload.cpu + off + DK_UNIFORM_BUF_ALIGNMENT, vsInit, sizeof(vsInit));
        boundVsYScale = vsYScale;
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Fragment, 0, fsUbo, DK_UNIFORM_BUF_ALIGNMENT);
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, 0, vsUbo, DK_UNIFORM_BUF_ALIGNMENT);
        vsUboBound = true;

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.depthClampEnable = 1;
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkColorWriteState cws;
        dkColorWriteStateDefaults(&cws);
        dkCmdBufBindColorWriteState(cmdbuf, &cws);
        DkBlendState bs;
        dkBlendStateDefaults(&bs);
        dkBlendStateSetFactors(&bs, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_SrcAlpha,
                               DkBlendFactor_InvSrcAlpha);
        dkCmdBufBindBlendState(cmdbuf, 0, &bs);
        dkCmdBufTiledCacheOp(cmdbuf, DkTiledCacheOp_Disable);

        MarkAllDirty();
        BindFramebufferTargets(curFb);
    }

    void MarkAllDirty() {
        shadersDirty = texturesDirty = viewportDirty = scissorDirty = true;
        fsParamsDirty = true;
        boundProg = nullptr;
        boundDepthState = boundDecal = boundBlend = -1;
        memset(boundHandles, 0xFF, sizeof(boundHandles));
    }

    void StartFrame() {
        const uint32_t slotIdx = frameIndex % frameSlotCount;
        cur = &slots[slotIdx];
        if (cur->submitted) {
            dkFenceWait(&cur->fence, -1);
            cur->submitted = false;
        }
        ProcessDeferred(*cur);
        if (uboDiagFrames > 0 && slotFsUboCpu[slotIdx] != nullptr) {
            // What the GPU left in the fragment UBO after the frame two ago (push constants included)
            const int32_t* u = reinterpret_cast<const int32_t*>(slotFsUboCpu[slotIdx]);
            fprintf(stderr,
                    "[dkdiag] fsUbo after frame: frame %d noise %f prim %f size %d %d %d %d filt %d %d | cpu-side size "
                    "%d %d\n",
                    u[0], *(const float*)&u[1], *(const float*)&u[2], u[4], u[5], u[6], u[7], u[8], u[9],
                    fsParams.texSize[0], fsParams.texSize[1]);
            uboDiagFrames--;
        }
        cur->upload.offset = 0;
        stagingPrefixSubmitted = false;

        const bool wantVsync = cvars->GetInteger(CVAR_VSYNC_ENABLED, 1) != 0;
        if (wantVsync != vsync && swapchain) {
            vsync = wantVsync;
            dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        }

        CheckQueue("acquire");
        DKTRACE("acquire (frame %u)", frameIndex);
        swapSlot = dkQueueAcquireImage(queue, swapchain);
        DKTRACE("acquired slot %d", swapSlot);
        fbs[0].color = swapImages[swapSlot];
        fbs[0].hasColor = true;

        frameCount++;
        fsParams.frameCount = frameCount;
        phase = FramePhase::Recording;
        curFb = 0;
        vsYScale = 1.0f;
        BeginCommands();
        if (!swapImageInitialized[swapSlot]) {
            ClearFramebuffer(true, false);
            swapImageInitialized[swapSlot] = true;
        }

        if (!pendingUploads.empty()) {
            const uint32_t savedTile = curTile;
            const uint32_t savedTex = curTexIds[0];
            std::vector<PendingUpload> uploads;
            uploads.swap(pendingUploads);
            for (auto& u : uploads) {
                if (u.texId >= textures.size() || !textures[u.texId].allocated) {
                    continue; // deleted while its upload was waiting for a frame
                }
                curTile = 0;
                curTexIds[0] = u.texId;
                UploadTexture(u.rgba.data(), u.width, u.height);
            }
            curTile = savedTile;
            curTexIds[0] = savedTex;
        }
    }

    void EndFrame() {
        if (!Recording()) {
            return;
        }
        CheckQueue("submit");
        DKTRACE("submit + present");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        // The swapchain manages image presentation separately from frame storage.
        if (fenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
        dkQueuePresentImage(queue, swapchain, swapSlot);
        if (!fenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
        dkQueueFlush(queue);
        cur->submitted = true;
        phase = FramePhase::Idle;
        DKTRACE("frame %u done", frameIndex);
        if (gDkTraceFrames > 0) {
            gDkTraceFrames--;
        }
        frameIndex++;
    }

    // Submits what was recorded, waits for the GPU and starts a new command list on the same
    // slot (used for read-backs and when a ring runs out of space).
    void FlushAndWait() {
        if (!Recording()) {
            return;
        }
        CheckQueue("flush");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        dkQueueWaitIdle(queue);
        cur->upload.offset = 0;
        BeginCommands();
    }

    // Read-backs: inside a frame they are recorded into the frame's commands (then flushed and
    // waited for); between frames (the game asks for pixel depth from its update) they get a
    // small command list of their own, after everything already submitted.
    void BeginReadback() {
        if (Recording()) {
            RequestBarrier();
            EmitPendingBarrier();
            return;
        }
        FrameSlot* s = cur ? cur : &slots[frameIndex % frameSlotCount];
        if (s->submitted) {
            // Immediate readback may borrow the slot's overflow command memory.
            dkFenceWait(&s->fence, -1);
            s->submitted = false;
        }
        cur = s;
        dkCmdBufClear(cmdbuf);
        s->extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, immCmdMem, 0, kImmediateCmdMemSize);
        phase = FramePhase::Immediate;
        dkCmdBufBarrier(cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    }

    void EndReadback() {
        if (Recording()) {
            FlushAndWait();
            return;
        }
        CheckQueue("readback");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        dkQueueWaitIdle(queue);
        phase = FramePhase::Idle;
    }

    void MaybeSubmitStagingPrefix(uint32_t bytes, uint32_t alignment) {
        if (!stagingPrefixEnabled || !Recording() || stagingPrefixSubmitted) {
            return;
        }
        const auto& upload = cur->upload;
        const size_t end = size_t(AlignUp(upload.offset, alignment)) + bytes;
        if (end <= kUploadRingSize || end > upload.size) {
            return;
        }

        CheckQueue("staging prefix");
        // FinishList advances the recording cursor. The slot keeps both command
        // and upload memory live until its fence retires the entire frame.
        const DkCmdList list = dkCmdBufFinishList(cmdbuf);
        if (list) {
            stagingPrefixSubmitted = true;
            dkQueueSubmitCommands(queue, list);
            SPDLOG_DEBUG("deko3d: submitted staging prefix at {} bytes", end);
            dkQueueFlush(queue);
        }
    }

    uint32_t UploadAlloc(uint32_t size, uint32_t align, uint8_t** cpuOut, DkGpuAddr* gpuOut) {
        MaybeSubmitStagingPrefix(size, align);
        uint32_t off = cur->upload.Alloc(size, align);
        if (off == UINT32_MAX) {
            SPDLOG_WARN("deko3d: upload ring full ({} MiB), flushing", cur->upload.size >> 20);
            FlushAndWait();
            off = cur->upload.Alloc(size, align);
            if (off == UINT32_MAX) {
                SPDLOG_CRITICAL("deko3d: upload of {} bytes does not fit the ring", size);
                return UINT32_MAX;
            }
        }
        *cpuOut = cur->upload.cpu + off;
        *gpuOut = cur->upload.gpu + off;
        return off;
    }

    void DeferFree(const DeferredFree& d) {
        FrameSlot& s = cur ? *cur : slots[frameIndex % frameSlotCount];
        s.deferred.push_back(d);
    }

    void ProcessDeferred(FrameSlot& s) {
        for (auto& d : s.deferred) {
            images.Free(d.mem);
            if (d.texId) {
                freeTexIds.push_back(d.texId);
            }
        }
        s.deferred.clear();
    }

    // A barrier before the next draw: makes uploads/copies/descriptor writes and render-target
    // writes visible to texture sampling.
    void RequestBarrier() {
        pendingBarrier = std::max(pendingBarrier, Barrier::Fragments);
    }

    void RequestFullBarrier() {
        pendingBarrier = Barrier::Full;
    }

    // Outside a frame there is no command list to put the barrier in: it stays owed and goes
    // out before the first draw of the next frame.
    void EmitPendingBarrier() {
        if (pendingBarrier == Barrier::None || !Recording()) {
            return;
        }
        dkCmdBufBarrier(cmdbuf, pendingBarrier == Barrier::Full ? DkBarrier_Full : DkBarrier_Fragments,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
        pendingBarrier = Barrier::None;
        barrierEpoch++;
    }

    // ------------------------------------------------------------------ textures

    uint32_t AllocTexId() {
        uint32_t id;
        if (!freeTexIds.empty()) {
            id = freeTexIds.back();
            freeTexIds.pop_back();
        } else {
            id = (uint32_t)textures.size();
            if (id >= kMaxImageDescriptors) {
                SPDLOG_CRITICAL("deko3d: out of texture slots ({})", kMaxImageDescriptors);
                return 0;
            }
            textures.emplace_back();
        }
        textures[id] = TextureDk{};
        textures[id].allocated = true;
        return id;
    }

    void WriteImageDescriptor(uint32_t id, const DkImage& image) {
        DkImageView view;
        dkImageViewDefaults(&view, &image);
        DkImageDescriptor desc;
        dkImageDescriptorInitialize(&desc, &view, false, false);
        if (Recording()) {
            dkCmdBufPushData(cmdbuf, imageDescAddr + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        } else {
            memcpy(descMem.cpu + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        }
        RequestBarrier();
    }

    // Protect the descriptor and image before overwriting them. Epochs
    // describe recorded GPU ordering, not completion on the CPU.
    void GuardTextureWrite(TextureDk& texture) {
        if (!Recording()) {
            // A new descriptor has no queued readers. An existing descriptor
            // can still be sampled by submitted Fast3D or ImGui work, even
            // when a later barrier has already advanced the recording epoch.
            if (texture.hasImage) {
                dkQueueWaitIdle(queue);
                ++barrierEpoch;
            }
            return;
        }
        if (texture.lastUseSerial == barrierEpoch) {
            RequestBarrier();
            EmitPendingBarrier();
        }
    }

    void UploadTexture(const uint8_t* rgba, uint32_t w, uint32_t h) {
        if (w == 0 || h == 0 || w > kMaxTextureSize || h > kMaxTextureSize) {
            return;
        }
        constexpr uint32_t alignment = 256;
        const uint32_t stride = w * 4;
        const uint32_t imageBytes = stride * h;
        const uint32_t id = curTexIds[curTile];
        if (id == 0 || id >= textures.size()) {
            return;
        }
        if (!Recording()) {
            pendingUploads.push_back({ id, w, h, std::vector<uint8_t>(rgba, rgba + imageBytes) });
            return;
        }
        TextureDk& t = textures[id];
        GuardTextureWrite(t);

        // Copy into a fresh image. Earlier draws may still sample the old one.
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        ImageTileSizeFix(lm, h);
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const auto memory =
            images.Alloc(static_cast<uint32_t>(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));
        DkImage image;
        dkImageInitialize(&image, &layout, images.Mem(memory), memory.offset);
        DkImageView view;
        dkImageViewDefaults(&view, &image);

        // Keep ordinary uploads in one copy. For a texture larger than the ring,
        // fill the remaining whole rows before reusing staging after retirement.
        // BeginCommands reserves these uniforms again after every retirement.
        const uint32_t uploadCapacity = cur->upload.size - AlignUp(kFrameUniformBytes, alignment);
        const bool split = imageBytes > uploadCapacity;
        for (uint32_t y = 0; y < h;) {
            uint32_t rows = h - y;
            if (split) {
                const auto& upload = cur->upload;
                const uint32_t available = (upload.size - AlignUp(upload.offset, alignment)) / stride;
                rows = std::min(rows, available != 0 ? available : uploadCapacity / stride);
            }

            uint8_t* cpu;
            DkGpuAddr gpu;
            const uint32_t bytes = rows * stride;
            if (UploadAlloc(bytes, alignment, &cpu, &gpu) == UINT32_MAX) {
                DeferFree({ memory, 0 });
                return;
            }
            memcpy(cpu, rgba + size_t(y) * stride, bytes);
            const DkCopyBuf src = { gpu, 0, 0 };
            const DkImageRect rect = { 0, y, 0, w, rows, 1 };
            dkCmdBufCopyBufferToImage(cmdbuf, &src, &view, &rect, 0);
            y += rows;
        }

        if (t.hasImage) {
            DeferFree({ t.mem, 0 });
        }
        t.mem = memory;
        t.image = image;
        t.hasImage = true;
        t.width = w;
        t.height = h;
        RequestFullBarrier();
        WriteImageDescriptor(id, t.image);
        texturesDirty = true;
    }

    static uint8_t WrapIndex(uint32_t cm) {
        switch (cm & 3) {
            case G_TX_NOMIRROR | G_TX_WRAP:
                return 0;
            case G_TX_MIRROR | G_TX_WRAP:
                return 1;
            case G_TX_NOMIRROR | G_TX_CLAMP:
                return 2;
            default:
                return 3; // mirror + clamp
        }
    }

    void SetSamplerParameters(int tile, bool linear, uint32_t cms, uint32_t cmt) {
        const uint32_t id = curTexIds[tile];
        if (id == 0 || id >= textures.size()) {
            return;
        }
        TextureDk& t = textures[id];
        const bool useLinear = linear && filterMode == FILTER_LINEAR;
        t.sampler = (uint8_t)((useLinear ? 16 : 0) | (WrapIndex(cms) << 2) | WrapIndex(cmt));
        t.filtering = !linear ? FILTER_LINEAR : FILTER_THREE_POINT;
        texturesDirty = true;
        fsParamsDirty = true;
    }

    // ------------------------------------------------------------------ framebuffers

    void CreateDepthImage(FramebufferDk& fb, uint32_t w, uint32_t h) {
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.flags = DkImageFlags_UsageRender;
        lm.format = DkImageFormat_Z24S8;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        fb.depthMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
        dkImageInitialize(&fb.depth, &layout, images.Mem(fb.depthMem), fb.depthMem.offset);
        fb.hasDepthImage = true;
    }

    int CreateFramebuffer() {
        DKTRACE("CreateFramebuffer");
        FramebufferDk fb;
        fb.texId = AllocTexId();
        textures[fb.texId].isFramebuffer = true;
        fbs.push_back(fb);
        return (int)fbs.size() - 1;
    }

    void UpdateFramebufferParameters(int id, uint32_t w, uint32_t h, bool invertY, bool hasDepth) {
        w = std::max(w, 1u);
        h = std::max(h, 1u);
        if (id == 0) {
            // The screen size follows the operation mode, whatever size the caller remembers
            int dw, dh;
            Ship::Switch::GetDisplaySize(&dw, &dh);
            w = dw;
            h = dh;
            if (!swapchain || w != swapWidth || h != swapHeight) {
                if (Recording()) {
                    SPDLOG_WARN("deko3d: swapchain resize requested mid-frame; deferred");
                } else {
                    CreateSwapchain(w, h);
                }
            }
            fbs[0].invertY = invertY;
            return;
        }
        FramebufferDk& fb = fbs[id];
        const bool sizeChanged = fb.width != w || fb.height != h;
        if (sizeChanged || !fb.hasColor) {
            TextureDk& t = textures[fb.texId];
            GuardTextureWrite(t);
            if (fb.hasColor) {
                DeferFree({ fb.colorMem, 0 });
            }
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
            lm.format = DkImageFormat_RGBX8_Unorm; // like OpenGL's GL_RGB8: alpha reads as 1
            lm.dimensions[0] = w;
            lm.dimensions[1] = h;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            fb.colorMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&fb.color, &layout, images.Mem(fb.colorMem), fb.colorMem.offset);
            fb.hasColor = true;
            t.image = fb.color;
            t.hasImage = true;
            t.width = w;
            t.height = h;
            t.sampler = 16 | (2 << 2) | 2; // linear, clamp
            WriteImageDescriptor(fb.texId, fb.color);
        }
        if (hasDepth && (sizeChanged || !fb.hasDepthImage)) {
            if (fb.hasDepthImage) {
                DeferFree({ fb.depthMem, 0 });
                fb.hasDepthImage = false;
            }
            CreateDepthImage(fb, w, h);
        }
        fb.width = w;
        fb.height = h;
        fb.invertY = invertY;
        fb.hasDepth = hasDepth;
        if (id == curFb && Recording()) {
            BindFramebufferTargets(id);
        }
    }

    void BindFramebufferTargets(int id) {
        FramebufferDk& fb = fbs[id];
        if (!fb.hasColor) {
            return;
        }
        DkImageView colorView, depthView;
        dkImageViewDefaults(&colorView, &fb.color);
        const bool depth = fb.hasDepthImage && (id == 0 || fb.hasDepth);
        if (depth) {
            dkImageViewDefaults(&depthView, &fb.depth);
        }
        dkCmdBufBindRenderTarget(cmdbuf, &colorView, depth ? &depthView : nullptr);
        viewportDirty = scissorDirty = true;
    }

    void StartDrawToFramebuffer(int id, float noise) {
        if (noise != 0.0f) {
            noiseScale = 1.0f / noise;
            if (fsParams.noiseScale != noiseScale) {
                fsParams.noiseScale = noiseScale;
                fsParamsDirty = true;
            }
        }
        if (id != curFb) {
            // Render-target writes must land before anything samples or copies them
            RequestBarrier();
            EmitPendingBarrier();
        }
        curFb = id;
        // Offscreen targets keep OpenGL's row order (y negated); framebuffer 0 is presented upright
        vsYScale = id == 0 ? 1.0f : -1.0f;
        if (Recording()) {
            BindFramebufferTargets(id);
        }
    }

    // OpenGL rectangle (origin bottom-left) -> deko3d rectangle (origin top-left) for the current
    // target. Offscreen targets keep OpenGL rows, so only framebuffer 0 needs flipping.
    void ToTargetRect(int fbId, int& x, int& y, int w, int h) const {
        if (fbId == 0) {
            y = (int)fbs[0].height - y - h;
        }
        (void)x;
        (void)w;
    }

    void ClearFramebuffer(bool color, bool depth) {
        if (!Recording()) {
            return;
        }
        const FramebufferDk& fb = fbs[curFb];
        DkScissor full = { 0, 0, fb.width, fb.height };
        dkCmdBufSetScissors(cmdbuf, 0, &full, 1);
        if (color) {
            dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        if (depth && fb.hasDepthImage) {
            dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        }
        scissorDirty = true;
    }

    void ClearDepthRegion(int x, int y, int w, int h) {
        const FramebufferDk& fb = fbs[curFb];
        if (!Recording() || !fb.hasDepthImage) {
            return;
        }
        ToTargetRect(curFb, x, y, w, h);
        DkScissor sc = ClampScissor(fb, x, y, w, h);
        dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
        dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        scissorDirty = true;
    }

    static DkScissor ClampScissor(const FramebufferDk& fb, int x, int y, int w, int h) {
        int x0 = std::clamp(x, 0, (int)fb.width), y0 = std::clamp(y, 0, (int)fb.height);
        int x1 = std::clamp(x + w, 0, (int)fb.width), y1 = std::clamp(y + h, 0, (int)fb.height);
        return { (uint32_t)x0, (uint32_t)y0, (uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0) };
    }

    // OpenGL window y (bottom-up) -> image row, for a framebuffer
    int GlYToRow(int fbId, int y) const {
        return fbId == 0 ? (int)fbs[0].height - y : y;
    }

    void CopyFramebuffer(int dstId, int srcId, int srcX0, int srcY0, int srcX1, int srcY1, int dstX0, int dstY0,
                         int dstX1, int dstY1) {
        if (!Recording() || dstId >= (int)fbs.size() || srcId >= (int)fbs.size()) {
            return;
        }
        const FramebufferDk& src = fbs[srcId];
        const FramebufferDk& dst = fbs[dstId];
        if (!src.hasColor || !dst.hasColor) {
            return;
        }
        // Same coordinate adjustments as the OpenGL backend, which works in OpenGL window space
        if (!src.invertY) {
            int temp = srcY1 - srcY0;
            srcY1 = src.height - srcY0;
            srcY0 = srcY1 - temp;
        }
        if (src.invertY != dst.invertY) {
            std::swap(srcY0, srcY1);
        }
        // OpenGL window space -> image rows
        srcY0 = GlYToRow(srcId, srcY0);
        srcY1 = GlYToRow(srcId, srcY1);
        dstY0 = GlYToRow(dstId, dstY0);
        dstY1 = GlYToRow(dstId, dstY1);

        uint32_t flags = DkBlitFlag_FilterNearest;
        const bool srcFlipX = srcX0 > srcX1, srcFlipY = srcY0 > srcY1;
        const bool dstFlipX = dstX0 > dstX1, dstFlipY = dstY0 > dstY1;
        if (srcFlipX != dstFlipX) {
            flags |= DkBlitFlag_FlipX;
        }
        if (srcFlipY != dstFlipY) {
            flags |= DkBlitFlag_FlipY;
        }
        auto norm = [](int a, int b, int limit, uint32_t& start, uint32_t& len) {
            int lo = std::clamp(std::min(a, b), 0, limit), hi = std::clamp(std::max(a, b), 0, limit);
            start = lo;
            len = hi - lo;
        };
        DkImageRect sr = { 0, 0, 0, 0, 0, 1 }, dr = { 0, 0, 0, 0, 0, 1 };
        norm(srcX0, srcX1, src.width, sr.x, sr.width);
        norm(srcY0, srcY1, src.height, sr.y, sr.height);
        norm(dstX0, dstX1, dst.width, dr.x, dr.width);
        norm(dstY0, dstY1, dst.height, dr.y, dr.height);
        if (!sr.width || !sr.height || !dr.width || !dr.height) {
            return;
        }
        RequestBarrier();
        EmitPendingBarrier();
        DkImageView sv, dv;
        dkImageViewDefaults(&sv, &src.color);
        dkImageViewDefaults(&dv, &dst.color);
        dkCmdBufBlitImage(cmdbuf, &sv, &sr, &dv, &dr, flags, 0);
        RequestFullBarrier();
    }

    void ReadFramebufferToCPU(int id, uint32_t w, uint32_t h, uint16_t* out) {
        if (id >= (int)fbs.size() || !fbs[id].hasColor) {
            return;
        }
        const FramebufferDk& fb = fbs[id];
        w = std::min(w, fb.width);
        h = std::min(h, fb.height);
        if (w * h * 4 > kReadbackSize) {
            return;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.color);
        // OpenGL rows start at the bottom; offscreen images already use that order
        DkImageRect r = { 0, id == 0 ? fb.height - h : 0, 0, w, h, 1 };
        DkCopyBuf dst = { readback.gpu, 0, 0 };
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, id == 0 ? DkBlitFlag_FlipY : 0);
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        const uint8_t* px = readback.cpu;
        for (uint32_t i = 0; i < w * h; i++) {
            uint8_t r8 = (px[i * 4 + 0] >> 3) & 0x1F;
            uint8_t g8 = (px[i * 4 + 1] >> 3) & 0x1F;
            uint8_t b8 = (px[i * 4 + 2] >> 3) & 0x1F;
            uint8_t a = px[i * 4 + 3] ? 1 : 0;
            out[i] = (r8 << 11) | (g8 << 6) | (b8 << 1) | a;
        }
    }

    std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
    GetPixelDepth(int id, const std::set<std::pair<float, float>>& coords) {
        std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff> res;
        if (id >= (int)fbs.size() || coords.empty()) {
            return res;
        }
        const FramebufferDk& fb = fbs[id];
        if (!fb.hasDepthImage) {
            // Nothing to read: answer "far" for every point, never an empty map (callers index it)
            for (const auto& c : coords) {
                res.emplace(c, (uint16_t)0xFFFC);
            }
            return res;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.depth);
        size_t i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            int x = (int)c.first;
            int y = (int)c.second;
            int glY = fb.invertY ? (int)fb.height - y : y; // as the OpenGL backend reads it
            int row = id == 0 ? (int)fb.height - 1 - glY : glY;
            x = std::clamp(x, 0, (int)fb.width - 1);
            row = std::clamp(row, 0, (int)fb.height - 1);
            DkImageRect r = { (uint32_t)x, (uint32_t)row, 0, 1, 1, 1 };
            DkCopyBuf dst = { readback.gpu + i * 4, 0, 0 };
            dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, 0);
            i++;
        }
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, (uint32_t)(i * 4));
        const uint32_t* vals = reinterpret_cast<const uint32_t*>(readback.cpu);
        i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            // Z24S8 is stored as depth << 8 | stencil, like GL_UNSIGNED_INT_24_8
            res.emplace(c, (uint16_t)((vals[i] >> 18) << 2));
            i++;
        }
        return res;
    }

    // ------------------------------------------------------------------ shaders

    static std::optional<std::string> IncludeLoader(const std::string& path) {
        if (!shaderResources) {
            return std::nullopt;
        }
        auto init = std::make_shared<Ship::ResourceInitData>();
        init->Type = (uint32_t)Ship::ResourceType::Shader;
        init->ByteOrder = Ship::Endianness::Native;
        init->Format = RESOURCE_FORMAT_BINARY;
        auto res = std::static_pointer_cast<Ship::Shader>(shaderResources->LoadResource(path, true, init));
        if (res == nullptr) {
            return std::nullopt;
        }
        return *static_cast<std::string*>(res->GetRawPointer());
    }

    std::string LoadTemplate(const CCFeatures& cc) {
        std::string path = "shaders/deko3d/default.shader.glsl";
        if (const char* custom = gfx_get_shader(cc.shader_id)) {
            // Custom shaders are written for OpenGL; a deko3d variant may ship next to them
            std::string candidate = std::string(custom) + ".deko3d.glsl";
            if (IncludeLoader(candidate)) {
                path = candidate;
            }
        }
        auto src = IncludeLoader(path);
        if (!src) {
            // soh.o2r from before the deko3d renderer: use the copy built into the executable
            static const char* kBuiltin =
#include "fast/deko3d_default_shader.inc"
                ;
            static bool warned = false;
            if (!warned) {
                SPDLOG_WARN("deko3d: {} not in the archives, using the built-in template", path);
                warned = true;
            }
            return kBuiltin;
        }
        return *src;
    }

    std::string BuildShader(const CCFeatures& cc, bool vertex) {
        struct IncludeScope {
            Ship::ResourceManager* previous;
            ~IncludeScope() {
                shaderResources = previous;
            }
        } scope{ std::exchange(shaderResources, resources.get()) };
        prism::Processor processor;
        prism::ContextItems ctx = {
            { "VERTEX_SHADER", vertex },
            { "o_c", M_ARRAY(cc.c, int, 2, 2, 4) },
            { "o_alpha", cc.opt_alpha },
            { "o_fog", cc.opt_fog },
            { "o_texture_edge", cc.opt_texture_edge },
            { "o_noise", cc.opt_noise },
            { "o_2cyc", cc.opt_2cyc },
            { "o_alpha_threshold", cc.opt_alpha_threshold },
            { "o_invisible", cc.opt_invisible },
            { "o_grayscale", cc.opt_grayscale },
            { "o_prim_depth", cc.opt_prim_depth },
            { "o_textures", M_ARRAY(cc.usedTextures, bool, 2) },
            { "o_masks", M_ARRAY(cc.used_masks, bool, 2) },
            { "o_blend", M_ARRAY(cc.used_blend, bool, 2) },
            { "o_clamp", M_ARRAY(cc.clamp, bool, 2, 2) },
            { "o_inputs", cc.numInputs },
            { "o_do_mix", M_ARRAY(cc.do_mix, bool, 2, 2) },
            { "o_do_single", M_ARRAY(cc.do_single, bool, 2, 2) },
            { "o_do_multiply", M_ARRAY(cc.do_multiply, bool, 2, 2) },
            { "o_color_alpha_same", M_ARRAY(cc.color_alpha_same, bool, 2) },
            { "FILTER_THREE_POINT", FILTER_THREE_POINT },
            { "FILTER_LINEAR", FILTER_LINEAR },
            { "FILTER_NONE", FILTER_NONE },
            { "srgb_mode", srgbMode },
            { "SHADER_0", SHADER_0 },
            { "SHADER_INPUT_1", SHADER_INPUT_1 },
            { "SHADER_INPUT_2", SHADER_INPUT_2 },
            { "SHADER_INPUT_3", SHADER_INPUT_3 },
            { "SHADER_INPUT_4", SHADER_INPUT_4 },
            { "SHADER_INPUT_5", SHADER_INPUT_5 },
            { "SHADER_INPUT_6", SHADER_INPUT_6 },
            { "SHADER_INPUT_7", SHADER_INPUT_7 },
            { "SHADER_TEXEL0", SHADER_TEXEL0 },
            { "SHADER_TEXEL0A", SHADER_TEXEL0A },
            { "SHADER_TEXEL1", SHADER_TEXEL1 },
            { "SHADER_TEXEL1A", SHADER_TEXEL1A },
            { "SHADER_1", SHADER_1 },
            { "SHADER_COMBINED", SHADER_COMBINED },
            { "SHADER_NOISE", SHADER_NOISE },
            { "o_three_point_filtering", filterMode == FILTER_THREE_POINT },
            { "append_formula", (InvokeFunc)append_formula },
            // Debug visualisation (0 = off, 1 = texcoord0 as colour, 2 = texture size/filter)
            { "dk_debug_mode", kDkDebugMode },
        };
        processor.populate(ctx);
        processor.load(LoadTemplate(cc));
        processor.bind_include_loader(IncludeLoader);
        return processor.process();
    }

    bool LoadDksh(const std::vector<uint8_t>& dksh, uam::Stage stage, DkShader& out, uint32_t& cursor, uint32_t limit) {
        const auto header = ParseDksh(dksh, stage);
        if (!header) {
            SPDLOG_ERROR("deko3d: bad DKSH");
            return false;
        }
        const uint32_t off = AlignUp(cursor, DK_SHADER_CODE_ALIGNMENT);
        if (off > limit || header->codeSize > limit - off) {
            SPDLOG_CRITICAL("deko3d: shader code heap full");
            return false;
        }
        cursor = off + header->codeSize;
        memcpy(codeHeap.cpu + off, dksh.data() + header->controlSize, header->codeSize);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, codeHeap.block, off);
        sm.control = dksh.data();
        dkShaderInitialize(&out, &sm);
        shaderCodeDirty = true;
        return true;
    }

    ShaderProgramDk* CreateProgram(uint64_t id0, uint64_t id1) {
        CCFeatures cc;
        gfx_cc_get_features(id0, id1, &cc);
        DKTRACE("CreateProgram %016llx/%016llx", (unsigned long long)id0, (unsigned long long)id1);
        const std::string vsSrc = BuildShader(cc, true);
        const std::string fsSrc = BuildShader(cc, false);
        if (!dumpedTexturedShader && cc.usedTextures[0]) {
            dumpedTexturedShader = true;
            fprintf(stderr, "[dkdiag] textured VS:\n%s\n[dkdiag] textured FS:\n%s\n", vsSrc.c_str(), fsSrc.c_str());
        }

        ShaderProgramDk& prg = programs[std::make_pair(id0, id1)];
        prg.id0 = id0;
        prg.id1 = id1;
        prg.numInputs = cc.numInputs;
        prg.usedTextures[0] = cc.usedTextures[0];
        prg.usedTextures[1] = cc.usedTextures[1];
        prg.usedTextures[2] = cc.used_masks[0];
        prg.usedTextures[3] = cc.used_masks[1];
        prg.usedTextures[4] = cc.used_blend[0];
        prg.usedTextures[5] = cc.used_blend[1];

        // Vertex layout: same order as the interpreter writes it (and as the OpenGL backend reads)
        struct Attr {
            int location;
            int floats;
        };
        std::vector<Attr> attrs;
        attrs.push_back({ 0, 4 });
        for (int i = 0; i < 2; i++) {
            if (cc.usedTextures[i]) {
                attrs.push_back({ 1 + i * 3, 2 });
                for (int j = 0; j < 2; j++) {
                    if (cc.clamp[i][j]) {
                        attrs.push_back({ 2 + i * 3 + j, 1 });
                    }
                }
            }
        }
        if (cc.opt_fog) {
            attrs.push_back({ 7, 4 });
        }
        if (cc.opt_grayscale) {
            attrs.push_back({ 8, 4 });
        }
        for (int i = 0; i < cc.numInputs; i++) {
            attrs.push_back({ 9 + i, cc.opt_alpha ? 4 : 3 });
        }
        static const DkVtxAttribSize sizes[5] = { DkVtxAttribSize_1x32, DkVtxAttribSize_1x32, DkVtxAttribSize_2x32,
                                                  DkVtxAttribSize_3x32, DkVtxAttribSize_4x32 };
        int maxLoc = 0;
        uint32_t offset = 0;
        for (auto& a : attrs) {
            maxLoc = std::max(maxLoc, a.location);
        }
        prg.numAttribs = maxLoc + 1;
        for (uint32_t l = 0; l < prg.numAttribs; l++) {
            prg.attribs[l] = DkVtxAttribState{};
            prg.attribs[l].isFixed = 1;
            prg.attribs[l].size = DkVtxAttribSize_1x32;
            prg.attribs[l].type = DkVtxAttribType_Float;
        }
        for (auto& a : attrs) {
            DkVtxAttribState& s = prg.attribs[a.location];
            s.bufferId = 0;
            s.isFixed = 0;
            s.offset = offset;
            s.size = sizes[a.floats];
            s.type = DkVtxAttribType_Float;
            offset += a.floats * 4;
        }
        prg.stride = offset;
        prg.vsSrc = vsSrc;
        prg.fsSrc = fsSrc;

        const auto vsBin = compiler.Get(uam::Stage::Vertex, vsSrc);
        const auto fsBin = compiler.Get(uam::Stage::Fragment, fsSrc);
        DKTRACE("dksh vs %zu fs %zu", vsBin.size(), fsBin.size());
        prg.valid = !vsBin.empty() && !fsBin.empty() &&
                    LoadDksh(vsBin, uam::Stage::Vertex, prg.vs, codeHeap.offset, kFast3dShaderCodeLimit) &&
                    LoadDksh(fsBin, uam::Stage::Fragment, prg.fs, codeHeap.offset, kFast3dShaderCodeLimit);
        DKTRACE("program valid %d", prg.valid ? 1 : 0);
        if (!prg.valid) {
            SPDLOG_ERROR("deko3d: shader {:016x}/{:016x} unavailable; its draws are skipped", id0, id1);
        }
        return &prg;
    }

    // ------------------------------------------------------------------ draws

    void FlushState() {
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }
        EmitPendingBarrier();

        if (shadersDirty || boundProg != curProg) {
            DkShader const* shaders[2] = { &curProg->vs, &curProg->fs };
            dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
            dkCmdBufBindVtxAttribState(cmdbuf, curProg->attribs, curProg->numAttribs);
            DkVtxBufferState vbs = { curProg->stride, 0 };
            dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
            boundProg = curProg;
            shadersDirty = false;
            texturesDirty = true;
        }

        if (!vsUboBound) {
            dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, 0, vsUbo, DK_UNIFORM_BUF_ALIGNMENT);
            vsUboBound = true;
            boundVsYScale = 0.0f;
        }
        if (boundVsYScale != vsYScale) {
            float v[4] = { 1.0f, vsYScale, 1.0f, 1.0f };
            dkCmdBufPushConstants(cmdbuf, vsUbo, DK_UNIFORM_BUF_ALIGNMENT, 0, sizeof(v), v);
            boundVsYScale = vsYScale;
        }

        // Textures and their per-draw uniforms
        FsParams p = fsParams;
        p.primDepth = primDepth;
        DkResHandle handles[SHADER_MAX_TEXTURES];
        for (int i = 0; i < SHADER_MAX_TEXTURES; i++) {
            uint32_t id = curTexIds[i];
            if (id >= textures.size() || !textures[id].hasImage) {
                id = 0;
            }
            const TextureDk& t = textures[id];
            handles[i] = dkMakeTextureHandle(id, t.sampler);
            if (curProg->usedTextures[i] && id) {
                textures[id].lastUseSerial = barrierEpoch;
            }
        }
        const TextureDk& t0 = textures[curTexIds[0] < textures.size() ? curTexIds[0] : 0];
        const TextureDk& t1 = textures[curTexIds[1] < textures.size() ? curTexIds[1] : 0];
        p.texSize[0] = t0.width;
        p.texSize[1] = t0.height;
        p.texSize[2] = t1.width;
        p.texSize[3] = t1.height;
        p.texFiltering[0] = t0.filtering;
        p.texFiltering[1] = t1.filtering;
        if (texturesDirty || memcmp(handles, boundHandles, sizeof(handles)) != 0) {
            dkCmdBufBindTextures(cmdbuf, DkStage_Fragment, 0, handles, SHADER_MAX_TEXTURES);
            memcpy(boundHandles, handles, sizeof(handles));
            texturesDirty = false;
        }
        if (fsParamsDirty || memcmp(&p, &fsParams, sizeof(p)) != 0) {
            fsParams = p;
            dkCmdBufPushConstants(cmdbuf, fsUbo, DK_UNIFORM_BUF_ALIGNMENT, 0, sizeof(fsParams), &fsParams);
            fsParamsDirty = false;
        }

        const FramebufferDk& fb = fbs[curFb];
        if (viewportDirty) {
            int x = vpX, y = vpY;
            ToTargetRect(curFb, x, y, vpW, vpH);
            DkViewport vp = { (float)x, (float)y, (float)vpW, (float)vpH, 0.0f, 1.0f };
            dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);
            viewportDirty = false;
        }
        if (scissorDirty) {
            int x = scX, y = scY;
            ToTargetRect(curFb, x, y, scW, scH);
            DkScissor sc = ClampScissor(fb, x, y, scW, scH);
            dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
            scissorDirty = false;
        }

        const int8_t depthState = (int8_t)((depthTest ? 1 : 0) | (depthMask ? 2 : 0) | (decal ? 4 : 0));
        if (depthState != boundDepthState) {
            DkDepthStencilState ds;
            dkDepthStencilStateDefaults(&ds);
            if (depthTest || depthMask) {
                ds.depthTestEnable = 1;
                ds.depthWriteEnable = depthMask ? 1 : 0;
                ds.depthCompareOp = depthTest ? (decal ? DkCompareOp_Lequal : DkCompareOp_Less) : DkCompareOp_Always;
            } else {
                ds.depthTestEnable = 0;
                ds.depthWriteEnable = 0;
            }
            dkCmdBufBindDepthStencilState(cmdbuf, &ds);
            boundDepthState = depthState;
        }
        float slopeBias = 0.0f;
        if (decal) {
            switch (cvars->GetInteger(CVAR_Z_FIGHTING_MODE, 0)) {
                case 1:
                    slopeBias = -static_cast<float>(fb.height) / 120.0f;
                    break;
                case 2:
                    slopeBias = -static_cast<float>(fb.height) / 100.0f;
                    break;
                default:
                    slopeBias = -2.0f;
                    break;
            }
        }
        if (static_cast<int8_t>(decal) != boundDecal || slopeBias != boundSlopeBias) {
            DkRasterizerState rs;
            dkRasterizerStateDefaults(&rs);
            rs.depthClampEnable = 1;
            rs.cullMode = DkFace_None;
            if (decal) {
                rs.depthBiasEnableMask = DkPolygonFlag_Fill;
                // glPolygonOffset(slopeBias, -2); Mesa's nvc0 doubles the units for the hardware
                dkCmdBufSetDepthBias(cmdbuf, -4.0f, 0.0f, slopeBias);
            }
            dkCmdBufBindRasterizerState(cmdbuf, &rs);
            boundDecal = decal;
            boundSlopeBias = slopeBias;
        }
        if ((int8_t)useAlpha != boundBlend) {
            DkColorState cs;
            dkColorStateDefaults(&cs);
            dkColorStateSetBlendEnable(&cs, 0, useAlpha);
            dkCmdBufBindColorState(cmdbuf, &cs);
            boundBlend = useAlpha;
        }
    }

    void DrawTriangles(float* vbo, size_t lenFloats, size_t numTris) {
        if (!Recording() || !curProg || !curProg->valid || numTris == 0) {
            return;
        }
        uint8_t* cpu;
        DkGpuAddr gpu;
        const uint32_t bytes = (uint32_t)(lenFloats * sizeof(float));
        if (UploadAlloc(bytes, 16, &cpu, &gpu) == UINT32_MAX) {
            return;
        }
        memcpy(cpu, vbo, bytes);
        DrawPackedTriangles(gpu, bytes, numTris);
    }

    void DrawPreparedTriangles(const std::shared_ptr<const std::vector<float>>& owner, std::span<const float> prefix,
                               std::span<const float> suffix) {
        if (!Recording() || !curProg || !curProg->valid || !owner || owner->empty()) {
            return;
        }

        const VertexPacket packet{ std::as_bytes(prefix), std::as_bytes(std::span<const float>(*owner)),
                                   std::as_bytes(suffix) };
        const size_t bytes = packet.Size();
        const size_t triangleBytes = size_t(curProg->stride) * 3;
        if (triangleBytes == 0 || bytes % triangleBytes != 0 || bytes > UINT32_MAX) {
            SPDLOG_ERROR("deko3d: invalid prepared vertex layout");
            return;
        }

        DkGpuAddr gpu;
        if (!preparedVertexAtlas.FindOrInsert(owner, packet, curProg->stride, gpu)) {
            if (bytes > cur->upload.size) {
                SPDLOG_ERROR("deko3d: prepared vertex packet exceeds the upload ring");
                return;
            }
            uint8_t* cpu;
            if (UploadAlloc(static_cast<uint32_t>(bytes), 16, &cpu, &gpu) == UINT32_MAX) {
                return;
            }
            packet.CopyTo(cpu);
        }
        DrawPackedTriangles(gpu, static_cast<uint32_t>(bytes), bytes / triangleBytes);
    }

    void DrawPackedTriangles(DkGpuAddr gpu, uint32_t bytes, size_t numTris) {
        if (!curProg->layoutChecked) {
            curProg->layoutChecked = true;
            const uint32_t vboFloats = (uint32_t)((bytes / sizeof(float)) / (numTris * 3));
            const uint32_t progFloats = curProg->stride / 4;
            static int reported = 0;
            if (vboFloats != progFloats && reported < 6) {
                reported++;
                std::string attrs;
                for (uint32_t l = 0; l < curProg->numAttribs; l++) {
                    const auto& a = curProg->attribs[l];
                    char b[64];
                    snprintf(b, sizeof(b), " L%u:%s@%u/0x%x", l, a.isFixed ? "fixed" : "buf", (unsigned)a.offset,
                             (unsigned)a.size);
                    attrs += b;
                }
                fprintf(stderr,
                        "[dkdiag] VBO MISMATCH prog %016llx/%016llx: vbo %u floats/vertex, program %u |%s\n"
                        "[dkdiag] VS:\n%s\n[dkdiag] FS:\n%s\n",
                        (unsigned long long)curProg->id0, (unsigned long long)curProg->id1, vboFloats, progFloats,
                        attrs.c_str(), curProg->vsSrc.c_str(), curProg->fsSrc.c_str());
            } else if (reported < 6) {
                static int okReported = 0;
                if (okReported++ < 8) {
                    fprintf(stderr, "[dkdiag] layout ok prog %016llx/%016llx: %u floats/vertex\n",
                            (unsigned long long)curProg->id0, (unsigned long long)curProg->id1, vboFloats);
                }
            }
        }
        FlushState();
        dkCmdBufBindVtxBuffer(cmdbuf, 0, gpu, bytes);
        dkCmdBufDraw(cmdbuf, DkPrimitive_Triangles, (uint32_t)numTris * 3, 1, 0, 0);
    }

    // ------------------------------------------------------------------ ImGui

    void ImGuiSetup() {
        DKTRACE("ImGuiSetup");
        auto vsBin = compiler.Get(uam::Stage::Vertex, kImGuiVs);
        auto fsBin = compiler.Get(uam::Stage::Fragment, kImGuiFs);
        imguiProg.valid = !vsBin.empty() && !fsBin.empty() &&
                          LoadDksh(vsBin, uam::Stage::Vertex, imguiProg.vs, imguiCodeOffset, kDkshMaxCodeSize) &&
                          LoadDksh(fsBin, uam::Stage::Fragment, imguiProg.fs, imguiCodeOffset, kDkshMaxCodeSize);
        imguiProg.numAttribs = 3;
        imguiProg.attribs[0] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, pos), DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 };
        imguiProg.attribs[1] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, uv), DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 };
        imguiProg.attribs[2] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, col), DkVtxAttribSize_4x8, DkVtxAttribType_Unorm, 0 };
        imguiProg.stride = sizeof(ImDrawVert);

        // Font atlas
        ImGuiIO& io = ImGui::GetIO();
        unsigned char* pixels;
        int w, h;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        imguiFontTex = AllocTexId();
        uint32_t savedTile = curTile, savedTex = curTexIds[0];
        curTile = 0;
        curTexIds[0] = imguiFontTex;
        UploadTexture(pixels, w, h);
        curTile = savedTile;
        curTexIds[0] = savedTex;
        io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        imguiState = imguiProg.valid ? ImGuiState::Ready : ImGuiState::Failed;
        if (imguiState == ImGuiState::Failed) {
            SPDLOG_CRITICAL("deko3d: ImGui shaders failed to compile; menus and popups will not be drawn");
        }
    }

    void ImGuiRender(ImDrawData* dd) {
        if (!Recording()) {
            return;
        }
        if (imguiState == ImGuiState::Uninitialized) {
            ImGuiSetup();
        }
        if (imguiState != ImGuiState::Ready) {
            return;
        }
        if (ImGui::GetIO().Fonts->TexID == (ImTextureID)0) {
            // The font atlas was rebuilt (e.g. a font size change): upload it again
            ImGuiIO& io = ImGui::GetIO();
            unsigned char* pixels;
            int w, h;
            io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
            uint32_t savedTile = curTile, savedTex = curTexIds[0];
            curTile = 0;
            curTexIds[0] = imguiFontTex;
            UploadTexture(pixels, w, h);
            curTile = savedTile;
            curTexIds[0] = savedTex;
            io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        }
        const int fbW = (int)(dd->DisplaySize.x * dd->FramebufferScale.x);
        const int fbH = (int)(dd->DisplaySize.y * dd->FramebufferScale.y);
        if (fbW <= 0 || fbH <= 0 || dd->CmdListsCount == 0) {
            return;
        }
        if (curFb != 0) {
            StartDrawToFramebuffer(0, 0.0f);
        }
        // Reserve all data for this draw together. A ring rollover between
        // allocations would lose the earlier reservations and their bindings.
        const auto vtxBytes = size_t(dd->TotalVtxCount) * sizeof(ImDrawVert);
        const auto idxBytes = size_t(dd->TotalIdxCount) * sizeof(ImDrawIdx);
        constexpr uint32_t vtxOffset = DK_UNIFORM_BUF_ALIGNMENT;
        if (vtxBytes > cur->upload.size || idxBytes > cur->upload.size) {
            return;
        }
        const uint32_t idxOffset = AlignUp(vtxOffset + static_cast<uint32_t>(vtxBytes), 16);
        const size_t packetBytes = idxOffset + idxBytes;
        if (packetBytes > cur->upload.size) {
            return;
        }
        uint8_t* cpu;
        DkGpuAddr gpu;
        if (UploadAlloc(static_cast<uint32_t>(packetBytes), DK_UNIFORM_BUF_ALIGNMENT, &cpu, &gpu) == UINT32_MAX) {
            return;
        }

        // UploadAlloc can start a fresh command list. Emit barriers and bind
        // state only after the ring reservation has succeeded.
        EmitPendingBarrier();
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }

        uint8_t* vertices = cpu + vtxOffset;
        uint8_t* indices = cpu + idxOffset;
        for (int n = 0; n < dd->CmdListsCount; n++) {
            const ImDrawList* list = dd->CmdLists[n];
            const size_t vertexBytes = list->VtxBuffer.Size * sizeof(ImDrawVert);
            const size_t indexBytes = list->IdxBuffer.Size * sizeof(ImDrawIdx);
            if (vertexBytes != 0) {
                memcpy(vertices, list->VtxBuffer.Data, vertexBytes);
            }
            if (indexBytes != 0) {
                memcpy(indices, list->IdxBuffer.Data, indexBytes);
            }
            vertices += vertexBytes;
            indices += indexBytes;
        }

        // ImGui pixels (y down) -> clip space (y up on deko3d)
        const float L = dd->DisplayPos.x, T = dd->DisplayPos.y;
        const float R = L + dd->DisplaySize.x, B = T + dd->DisplaySize.y;
        float st[4] = { 2.0f / (R - L), -2.0f / (B - T), -(R + L) / (R - L), (B + T) / (B - T) };
        memcpy(cpu, st, sizeof(st));
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, 0, gpu, DK_UNIFORM_BUF_ALIGNMENT);
        vsUboBound = false;

        DkShader const* shaders[2] = { &imguiProg.vs, &imguiProg.fs };
        dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
        dkCmdBufBindVtxAttribState(cmdbuf, imguiProg.attribs, imguiProg.numAttribs);
        DkVtxBufferState vbs = { imguiProg.stride, 0 };
        dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
        dkCmdBufBindVtxBuffer(cmdbuf, 0, gpu + vtxOffset, vtxBytes);
        dkCmdBufBindIdxBuffer(cmdbuf, sizeof(ImDrawIdx) == 2 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32,
                              gpu + idxOffset);

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkDepthStencilState ds;
        dkDepthStencilStateDefaults(&ds);
        ds.depthTestEnable = 0;
        ds.depthWriteEnable = 0;
        dkCmdBufBindDepthStencilState(cmdbuf, &ds);
        DkColorState cs;
        dkColorStateDefaults(&cs);
        dkColorStateSetBlendEnable(&cs, 0, true);
        dkCmdBufBindColorState(cmdbuf, &cs);
        DkViewport vp = { 0.0f, 0.0f, (float)fbs[0].width, (float)fbs[0].height, 0.0f, 1.0f };
        dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);

        const ImVec2 clipOff = dd->DisplayPos;
        const ImVec2 clipScale = dd->FramebufferScale;
        uint32_t vtxBase = 0, idxBase = 0;
        DkResHandle lastHandle = 0xFFFFFFFF;
        for (int n = 0; n < dd->CmdListsCount; n++) {
            const ImDrawList* cl = dd->CmdLists[n];
            for (int c = 0; c < cl->CmdBuffer.Size; c++) {
                const ImDrawCmd* cmd = &cl->CmdBuffer[c];
                if (cmd->UserCallback != nullptr) {
                    if (cmd->UserCallback != ImDrawCallback_ResetRenderState) {
                        cmd->UserCallback(cl, cmd);
                    }
                    continue;
                }
                ImVec2 cmin((cmd->ClipRect.x - clipOff.x) * clipScale.x, (cmd->ClipRect.y - clipOff.y) * clipScale.y);
                ImVec2 cmax((cmd->ClipRect.z - clipOff.x) * clipScale.x, (cmd->ClipRect.w - clipOff.y) * clipScale.y);
                cmin.x = std::max(cmin.x, 0.0f);
                cmin.y = std::max(cmin.y, 0.0f);
                cmax.x = std::min(cmax.x, (float)fbs[0].width);
                cmax.y = std::min(cmax.y, (float)fbs[0].height);
                if (cmax.x <= cmin.x || cmax.y <= cmin.y) {
                    continue;
                }
                DkScissor sc = { (uint32_t)cmin.x, (uint32_t)cmin.y, (uint32_t)(cmax.x - cmin.x),
                                 (uint32_t)(cmax.y - cmin.y) };
                dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);

                uint32_t texId = (uint32_t)(uintptr_t)cmd->GetTexID();
                if (texId >= textures.size() || !textures[texId].hasImage) {
                    texId = imguiFontTex;
                }
                const DkResHandle h = dkMakeTextureHandle(texId, kImGuiSampler);
                if (h != lastHandle) {
                    dkCmdBufBindTexture(cmdbuf, DkStage_Fragment, 0, h);
                    lastHandle = h;
                }
                textures[texId].lastUseSerial = barrierEpoch;
                dkCmdBufDrawIndexed(cmdbuf, DkPrimitive_Triangles, cmd->ElemCount, 1, idxBase + cmd->IdxOffset,
                                    (int32_t)(vtxBase + cmd->VtxOffset), 0);
            }
            vtxBase += cl->VtxBuffer.Size;
            idxBase += cl->IdxBuffer.Size;
        }
        // Fast3D draws after this rebind everything
        MarkAllDirty();
    }
};

// ---------------------------------------------------------------------------------------------
// 6. Entry points
// ---------------------------------------------------------------------------------------------

GfxRenderingAPIDeko3d::GfxRenderingAPIDeko3d(std::shared_ptr<Ship::ConsoleVariable> consoleVariables,
                                             std::shared_ptr<Ship::ResourceManager> resources)
    : mImpl(std::make_unique<Impl>(std::move(consoleVariables), std::move(resources))) {
}

GfxRenderingAPIDeko3d::~GfxRenderingAPIDeko3d() {
    Shutdown();
}

void GfxRenderingAPIDeko3d::Shutdown() {
    mImpl->Shutdown();
}

const char* GfxRenderingAPIDeko3d::GetName() {
    return "deko3d";
}

int GfxRenderingAPIDeko3d::GetMaxTextureSize() {
    return kMaxTextureSize;
}

GfxClipParameters GfxRenderingAPIDeko3d::GetClipParameters() {
    return { false, mImpl->fbs[mImpl->curFb].invertY };
}

void GfxRenderingAPIDeko3d::UnloadShader(ShaderProgram* oldPrg) {
}

void GfxRenderingAPIDeko3d::LoadShader(ShaderProgram* newPrg) {
    mImpl->curProg = reinterpret_cast<ShaderProgramDk*>(newPrg);
}

void GfxRenderingAPIDeko3d::ClearShaderCache() {
    // Raw backend calls can occur while the interpreter still holds live program references.
}

bool GfxRenderingAPIDeko3d::CanRetireFast3dShaders() const {
    return mImpl->codeHeap.block && mImpl->queue && mImpl->cmdbuf;
}

void GfxRenderingAPIDeko3d::RetireFast3dShaders() {
    if (!CanRetireFast3dShaders()) {
        return;
    }
    auto& renderer = *mImpl;
    if (renderer.codeHeap.offset != 0) {
        // The interpreter has flushed its old batch. Retire both submitted and
        // still-recording draws before reusing their executable memory.
        if (renderer.Recording()) {
            renderer.FlushAndWait();
        } else {
            dkQueueWaitIdle(renderer.queue);
        }
        renderer.codeHeap.offset = 0;
    }
    renderer.curProg = nullptr;
    renderer.boundProg = nullptr;
    renderer.shadersDirty = true;
    renderer.programs.clear();
}

ShaderProgram* GfxRenderingAPIDeko3d::CreateAndLoadNewShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto* prg = mImpl->CreateProgram(shaderId0, shaderId1);
    mImpl->curProg = prg;
    return reinterpret_cast<ShaderProgram*>(prg);
}

ShaderProgram* GfxRenderingAPIDeko3d::LookupShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto it = mImpl->programs.find(std::make_pair(shaderId0, shaderId1));
    return it == mImpl->programs.end() ? nullptr : reinterpret_cast<ShaderProgram*>(&it->second);
}

void GfxRenderingAPIDeko3d::ShaderGetInfo(ShaderProgram* prg, uint8_t* numInputs, bool usedTextures[2]) {
    auto* p = reinterpret_cast<ShaderProgramDk*>(prg);
    *numInputs = p->numInputs;
    usedTextures[0] = p->usedTextures[0];
    usedTextures[1] = p->usedTextures[1];
}

uint32_t GfxRenderingAPIDeko3d::NewTexture() {
    return mImpl->AllocTexId();
}

void GfxRenderingAPIDeko3d::SelectTexture(int tile, uint32_t textureId) {
    mImpl->curTexIds[tile] = textureId;
    mImpl->curTile = tile;
}

void GfxRenderingAPIDeko3d::UploadTexture(const uint8_t* rgba32Buf, uint32_t width, uint32_t height) {
    mImpl->UploadTexture(rgba32Buf, width, height);
}

void GfxRenderingAPIDeko3d::SetSamplerParameters(int sampler, bool linear_filter, uint32_t cms, uint32_t cmt) {
    mImpl->SetSamplerParameters(sampler, linear_filter, cms, cmt);
}

void GfxRenderingAPIDeko3d::SetDepthTestAndMask(bool depth_test, bool z_upd) {
    mImpl->depthTest = depth_test;
    mImpl->depthMask = z_upd;
}

void GfxRenderingAPIDeko3d::SetZmodeDecal(bool decal) {
    mImpl->decal = decal;
}

void GfxRenderingAPIDeko3d::SetViewport(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.vpX != x || i.vpY != y || i.vpW != width || i.vpH != height) {
        i.vpX = x;
        i.vpY = y;
        i.vpW = width;
        i.vpH = height;
        i.viewportDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetScissor(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.scX != x || i.scY != y || i.scW != width || i.scH != height) {
        i.scX = x;
        i.scY = y;
        i.scW = width;
        i.scH = height;
        i.scissorDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetUseAlpha(bool useAlpha) {
    mImpl->useAlpha = useAlpha;
}

void GfxRenderingAPIDeko3d::DrawTriangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    mImpl->DrawTriangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
}

GfxRenderingAPIDeko3d::PreparedVertices::PreparedVertices(std::shared_ptr<const std::vector<float>> vertices)
    : mVertices(std::move(vertices)) {
}

GfxRenderingAPIDeko3d::PreparedVertices GfxRenderingAPIDeko3d::PrepareVertices(std::span<const float> vertices) {
    auto copy = std::make_shared<std::vector<float>>(vertices.size());
    if (!vertices.empty()) {
        memcpy(copy->data(), vertices.data(), vertices.size_bytes());
    }
    return PreparedVertices(std::move(copy));
}

void GfxRenderingAPIDeko3d::DrawPreparedTriangles(const PreparedVertices& vertices, std::span<const float> prefix,
                                                  std::span<const float> suffix) {
    mImpl->DrawPreparedTriangles(vertices.mVertices, prefix, suffix);
}

void GfxRenderingAPIDeko3d::Init() {
    mImpl->Init();
}

void GfxRenderingAPIDeko3d::OnResize() {
}

void GfxRenderingAPIDeko3d::StartFrame() {
    mImpl->StartFrame();
}

void GfxRenderingAPIDeko3d::EndFrame() {
    mImpl->EndFrame();
}

void GfxRenderingAPIDeko3d::FinishRender() {
}

int GfxRenderingAPIDeko3d::CreateFramebuffer() {
    return mImpl->CreateFramebuffer();
}

void GfxRenderingAPIDeko3d::UpdateFramebufferParameters(int fb_id, uint32_t width, uint32_t height, uint32_t msaa_level,
                                                        bool opengl_invertY, bool render_target, bool has_depth_buffer,
                                                        bool can_extract_depth) {
    // MSAA is not implemented: framebuffers are single-sampled and "resolves" are copies
    mImpl->UpdateFramebufferParameters(fb_id, width, height, opengl_invertY, has_depth_buffer);
}

void GfxRenderingAPIDeko3d::StartDrawToFramebuffer(int fbId, float noiseScale) {
    mImpl->StartDrawToFramebuffer(fbId, noiseScale);
}

void GfxRenderingAPIDeko3d::CopyFramebuffer(int fbDstId, int fbSrcId, int srcX0, int srcY0, int srcX1, int srcY1,
                                            int dstX0, int dstY0, int dstX1, int dstY1) {
    mImpl->CopyFramebuffer(fbDstId, fbSrcId, srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1);
}

void GfxRenderingAPIDeko3d::ClearFramebuffer(bool color, bool depth) {
    mImpl->ClearFramebuffer(color, depth);
}

void GfxRenderingAPIDeko3d::ClearDepthRegion(int x, int y, int w, int h) {
    mImpl->ClearDepthRegion(x, y, w, h);
}

void GfxRenderingAPIDeko3d::ReadFramebufferToCPU(int fbId, uint32_t width, uint32_t height, uint16_t* rgba16Buf) {
    mImpl->ReadFramebufferToCPU(fbId, width, height, rgba16Buf);
}

void GfxRenderingAPIDeko3d::ResolveMSAAColorBuffer(int fbIdTarget, int fbIdSrc) {
    auto& src = mImpl->fbs[fbIdSrc];
    auto& dst = mImpl->fbs[fbIdTarget];
    mImpl->CopyFramebuffer(fbIdTarget, fbIdSrc, 0, 0, src.width, src.height, 0, 0, dst.width, dst.height);
}

std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
GfxRenderingAPIDeko3d::GetPixelDepth(int fb_id, const std::set<std::pair<float, float>>& coordinates) {
    return mImpl->GetPixelDepth(fb_id, coordinates);
}

void* GfxRenderingAPIDeko3d::GetFramebufferTextureId(int fbId) {
    return (void*)(uintptr_t)mImpl->fbs[fbId].texId;
}

void GfxRenderingAPIDeko3d::SelectTextureFb(int fbId) {
    SelectTexture(0, mImpl->fbs[fbId].texId);
}

void GfxRenderingAPIDeko3d::DeleteTexture(uint32_t texId) {
    auto& i = *mImpl;
    if (texId == 0 || texId >= i.textures.size() || !i.textures[texId].allocated || i.textures[texId].isFramebuffer) {
        return;
    }
    TextureDk& t = i.textures[texId];
    DeferredFree d;
    if (t.hasImage) {
        d.mem = t.mem;
    }
    d.texId = texId;
    i.DeferFree(d);
    t = TextureDk{};
}

void GfxRenderingAPIDeko3d::SetTextureFilter(FilteringMode mode) {
    gfx_texture_cache_clear();
    mImpl->filterMode = mode;
}

FilteringMode GfxRenderingAPIDeko3d::GetTextureFilter() {
    return mImpl->filterMode;
}

void GfxRenderingAPIDeko3d::SetSrgbMode() {
    mImpl->srgbMode = true;
}

bool GfxRenderingAPIDeko3d::IsSrgbModeEnabled() const {
    return mImpl->srgbMode;
}

ImTextureID GfxRenderingAPIDeko3d::GetTextureById(int id) {
    return reinterpret_cast<ImTextureID>((uintptr_t)id);
}

void GfxRenderingAPIDeko3d::SetCurrentPrimDepth(float depth) {
    mImpl->primDepth = depth;
}

void GfxRenderingAPIDeko3d::ImGuiInit() {
    // Resources are created on the first ImGui draw: the window and GUI start before Init()
}

void GfxRenderingAPIDeko3d::ImGuiShutdown() {
}

void GfxRenderingAPIDeko3d::ImGuiNewFrame() {
    // ImGui::NewFrame needs a built font atlas; the texture itself is uploaded on the first draw
    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts->IsBuilt()) {
        io.Fonts->Build();
    }
}

void GfxRenderingAPIDeko3d::ImGuiRenderDrawData(ImDrawData* drawData) {
    mImpl->ImGuiRender(drawData);
}

void GfxRenderingAPIDeko3d::SetVsync(bool enabled) {
    mImpl->vsync = enabled;
}

} // namespace Fast
#endif
