#include "ship/resource/archive/ArchiveManager.h"

#include <filesystem>
#include "spdlog/spdlog.h"

#include "ship/resource/archive/Archive.h"
#include "ship/resource/ResourceManager.h"
#ifdef INCLUDE_MPQ_SUPPORT
#include "ship/resource/archive/OtrArchive.h"
#endif
#include "ship/resource/archive/O2rArchive.h"
#include "ship/resource/archive/FolderArchive.h"
#include "ship/utils/StringHelper.h"
#include "ship/utils/glob.h"
#include "ship/utils/StrHash64.h"

namespace Ship {
ArchiveManager::ArchiveManager(std::shared_ptr<ResourceManager> resourceManager, std::shared_ptr<Keystore> keystore)
    : Component("ArchiveManager"), mResourceManager(resourceManager), mKeystore(std::move(keystore)) {
}

void ArchiveManager::Init(const std::vector<std::string>& archivePaths) {
    Init(archivePaths, {});
}

void ArchiveManager::Init(const std::vector<std::string>& archivePaths,
                          const std::unordered_set<uint32_t>& validGameVersions) {
    mValidGameVersions = validGameVersions;
    auto archives = GetArchiveListInPaths(archivePaths);
    for (const auto& archive : archives) {
        AddArchive(archive);
    }
    if (!mArchives.empty()) {
        MarkInitialized();
    }
}

ArchiveManager::~ArchiveManager() {
    if (auto logger = spdlog::default_logger()) {
        SPDLOG_LOGGER_TRACE(logger, "destruct archive manager");
    }
    // A mount can still be used by another inventory or by a caller holding it.
    // The archive itself closes its native handle when its last owner releases it.
}

std::shared_ptr<File> ArchiveManager::LoadFile(const std::string& filePath) {
    if (filePath == "") {
        return nullptr;
    }

    return LoadFile(CRC64(filePath.c_str()));
}

std::shared_ptr<File> ArchiveManager::LoadFile(uint64_t hash) {
    auto it = mFileToArchive.find(hash);
    auto archive = it == mFileToArchive.end() ? nullptr : it->second;
    return archive ? archive->LoadFile(hash) : nullptr;
}

bool ArchiveManager::HasFile(const std::string& filePath) {
    return HasFile(CRC64(filePath.c_str()));
}

bool ArchiveManager::HasFile(uint64_t hash) {
    return mFileToArchive.count(hash) > 0;
}

std::shared_ptr<Archive> ArchiveManager::GetArchiveFromFile(const std::string& filePath) {
    const auto it = mFileToArchive.find(CRC64(filePath.c_str()));
    return it == mFileToArchive.end() ? nullptr : it->second;
}

int32_t ArchiveManager::GetFilePriority(const ResourceIdentifier& identifier) {
    const uint64_t hash = identifier.IsPath() ? CRC64(identifier.GetPath().c_str()) : identifier.GetPathHash();

    auto it = mFileToArchive.find(hash);
    if (it == mFileToArchive.end() || it->second == nullptr) {
        return -1;
    }
    return it->second->GetPriority();
}

std::shared_ptr<std::vector<std::string>> ArchiveManager::ListFiles(const std::string& searchMask) {
    std::list<std::string> includes = {};
    if (!searchMask.empty()) {
        includes.push_back(searchMask);
    }
    return ListFiles(includes, {});
}

std::shared_ptr<std::vector<std::string>> ArchiveManager::ListFiles(const std::list<std::string>& includes,
                                                                    const std::list<std::string>& excludes) {
    auto list = std::make_shared<std::vector<std::string>>();
    for (const auto& [hash, path] : mHashes) {
        if (includes.empty() && excludes.empty()) {
            list->push_back(path);
            continue;
        }
        bool includeMatch = includes.empty();
        if (!includes.empty()) {
            for (std::string filter : includes) {
                if (glob_match(filter.c_str(), path.c_str())) {
                    includeMatch = true;
                    break;
                }
            }
        }
        bool excludeMatch = false;
        if (!excludes.empty()) {
            for (std::string filter : excludes) {
                if (glob_match(filter.c_str(), path.c_str())) {
                    excludeMatch = true;
                    break;
                }
            }
        }
        if (includeMatch && !excludeMatch) {
            list->push_back(path);
        }
    }
    return list;
}

std::shared_ptr<std::vector<std::string>> ArchiveManager::ListDirectories(const std::string& searchMask) {
    auto list = std::make_shared<std::vector<std::string>>();
    for (const std::string& dir : mDirectories) {
        if (glob_match(searchMask.c_str(), dir.c_str())) {
            list->push_back(dir);
        }
    }
    return list;
}

std::vector<uint32_t> ArchiveManager::GetGameVersions() {
    return mGameVersions;
}

void ArchiveManager::AddGameVersion(uint32_t newGameVersion) {
    mGameVersions.push_back(newGameVersion);
}

std::shared_ptr<std::vector<std::shared_ptr<Archive>>> ArchiveManager::GetArchives() {
    auto archives = std::make_shared<std::vector<std::shared_ptr<Archive>>>();
    for (const auto& archive : mArchives) {
        archives->push_back(archive);
    }
    return archives;
}

void ArchiveManager::ResetVirtualFileSystem() {
    // Store the original list of archives because we will clear it and re-add them.
    // The re-add will trigger the file virtual file system to get populated.
    auto archives = mArchives;
    mArchives.clear();
    mGameVersions.clear();
    mHashes.clear();
    mFileToArchive.clear();
    for (const auto& archive : archives) {
        archive->Unload();
        archive->Load();
        AddArchive(archive);
    }
}

void ArchiveManager::AddFileToVfs(uint64_t hash, const std::string& filePath, const std::shared_ptr<Archive>& archive) {
    mHashes[hash] = filePath;
    mFileToArchive[hash] = archive;

    // add foo hash to mHashes for foo.meta, but don't add it to mFileToArchive because we
    // don't know this archive has foo
    if (filePath.ends_with(".meta")) {
        const std::string basePath = filePath.substr(0, filePath.size() - 5);
        mHashes[CRC64(basePath.c_str())] = basePath;
    }
}

bool ArchiveManager::WriteFile(std::shared_ptr<Archive> archive, const std::string& filePath,
                               const std::vector<uint8_t>& data) {
    if (archive) {
        if (archive->WriteFile(filePath, data)) {
            auto hash = CRC64(filePath.c_str());
            AddFileToVfs(hash, filePath, archive);
            return true; // Successfully wrote file
        }
    }
    return false; // Failed to write file
}

size_t ArchiveManager::RemoveArchive(const std::string& path) {
    for (size_t i = 0; i < mArchives.size(); i++) {
        if (path == mArchives[i]->GetPath()) {
            mArchives[i]->Unload();
            mArchives.erase(mArchives.begin() + i);
            ResetVirtualFileSystem();
            return 1;
        }
    }

    return 0;
}

size_t ArchiveManager::RemoveArchive(std::shared_ptr<Archive> archive) {
    return RemoveArchive(archive->GetPath());
}

void ArchiveManager::SetArchives(std::shared_ptr<std::vector<std::shared_ptr<Archive>>> archives) {
    mArchives.clear();

    if (archives) {
        for (const auto& archive : *archives) {
            mArchives.push_back(archive);
        }
    }

    ResetVirtualFileSystem();
}

const std::string* ArchiveManager::HashToString(uint64_t hash) const {
    auto it = mHashes.find(hash);
    return it != mHashes.end() ? &it->second : nullptr;
}

const char* ArchiveManager::HashToCString(uint64_t hash) const {
    const std::string* hashStr = HashToString(hash);
    return hashStr != nullptr ? hashStr->c_str() : nullptr;
}

std::vector<std::string> ArchiveManager::GetArchiveListInPaths(const std::vector<std::string>& archivePaths) {
    std::vector<std::string> fileList = {};

    for (const auto& archivePath : archivePaths) {
        if (archivePath.length() > 0) {
            if (std::filesystem::is_directory(archivePath)) {
                bool hasAssetFiles = false;
                for (const auto& p : std::filesystem::directory_iterator(archivePath)) {
                    if (StringHelper::IEquals(p.path().extension().string(), ".otr") ||
                        StringHelper::IEquals(p.path().extension().string(), ".zip") ||
                        StringHelper::IEquals(p.path().extension().string(), ".mpq") ||
                        StringHelper::IEquals(p.path().extension().string(), ".o2r")) {
                        fileList.push_back(std::filesystem::absolute(p).string());
                        hasAssetFiles = true;
                    }
                }

                if (!hasAssetFiles) {
                    fileList.push_back(std::filesystem::absolute(archivePath).string());
                }
            } else if (std::filesystem::is_regular_file(archivePath)) {
                fileList.push_back(std::filesystem::absolute(archivePath).string());
            } else {
                SPDLOG_WARN("The archive at path {} does not exist", std::filesystem::absolute(archivePath).string());
            }
        } else {
            SPDLOG_WARN("No archive path supplied");
        }
    }

    return fileList;
}

std::shared_ptr<Archive> ArchiveManager::AddArchive(const std::string& archivePath) {
    const std::filesystem::path path = archivePath;
    const std::string extension = path.extension().string();
    std::shared_ptr<Archive> archive = nullptr;

    SPDLOG_INFO("Reading archive: {}", path.string());

    if (StringHelper::IEquals(extension, ".o2r") || StringHelper::IEquals(extension, ".zip")) {
        archive = std::make_shared<O2rArchive>(archivePath, nullptr, mKeystore);
#ifdef INCLUDE_MPQ_SUPPORT
    } else if (StringHelper::IEquals(extension, ".otr") || StringHelper::IEquals(extension, ".mpq")) {
        archive = std::make_shared<OtrArchive>(archivePath, nullptr, mKeystore);
#endif
    } else if (StringHelper::IEquals(extension, "")) {
        archive = std::make_shared<FolderArchive>(archivePath, nullptr, mKeystore);
    } else {
        // Not recognized file extension, trying with o2r
        SPDLOG_WARN("File extension \"{}\" not recognized, trying to create an o2r archive.", extension);
        archive = std::make_shared<O2rArchive>(archivePath, nullptr, mKeystore);
    }

    if (auto self = weak_from_this().lock()) {
        archive->mArchiveManager = std::static_pointer_cast<ArchiveManager>(self);
    } else if (auto manager = mResourceManager.lock()) {
        archive->mArchiveManager = manager->GetArchiveManager();
    }
    archive->Load();
    return AddArchive(archive);
}

std::shared_ptr<Archive> ArchiveManager::AddArchive(std::shared_ptr<Archive> archive) {
    if (!archive->IsInitialized()) {
        SPDLOG_WARN("Attempting to add unloaded Archive at {} to Archive Manager", archive->GetPath());
        return nullptr;
    }

    if (!mValidGameVersions.empty() && !mValidGameVersions.contains(archive->GetGameVersion())) {
        SPDLOG_WARN("Attempting to add Archive at {} with invalid Game Version {} to Archive Manager",
                    archive->GetPath(), archive->GetGameVersion());
        return nullptr;
    }

    SPDLOG_INFO("Adding Archive {} to Archive Manager", archive->GetPath());

    mArchives.push_back(archive);
    archive->SetPriority(static_cast<int32_t>(mArchives.size() - 1));
    if (archive->HasGameVersion()) {
        mGameVersions.push_back(archive->GetGameVersion());
    }
    const auto fileList = archive->ListFiles();
    for (auto& [hash, filename] : *fileList.get()) {
        AddFileToVfs(hash, filename, archive);

        size_t lastSlash = filename.find_last_of('/');
        if (lastSlash != std::string::npos) {
            std::string dir = filename.substr(0, lastSlash);
            mDirectories.insert(dir);
        }
    }
    return archive;
}

bool ArchiveManager::IsGameVersionValid(uint32_t gameVersion) {
    return mValidGameVersions.empty() || mValidGameVersions.contains(gameVersion);
}

#ifdef ENABLE_SCRIPTING
void ArchiveManager::SetUntrustedArchiveHandler(const UntrustedArchiveHandler& handler) {
    mUntrustedArchiveHandler = handler;
}

UntrustedArchiveHandler ArchiveManager::GetUntrustedArchiveHandler() const {
    return mUntrustedArchiveHandler;
}
#endif

} // namespace Ship
