#ifdef INCLUDE_MPQ_SUPPORT

#include "ship/resource/archive/OtrArchive.h"

#include "ship/utils/filesystemtools/FileHelper.h"
#include "ship/resource/archive/ArchiveManager.h"

#include "spdlog/spdlog.h"

namespace Ship {
OtrArchive::OtrArchive(const std::string& archivePath, std::shared_ptr<ResourceManager> resourceManager,
                       std::shared_ptr<Keystore> keystore)
    : Archive(archivePath, std::move(resourceManager), std::move(keystore)) {
    mHandle = nullptr;
}

OtrArchive::~OtrArchive() {
    if (auto logger = spdlog::default_logger()) {
        SPDLOG_LOGGER_TRACE(logger, "destruct otrarchive: {}", GetPath());
    }
    Close();
}

std::shared_ptr<File> OtrArchive::LoadFile(const std::string& filePath) {
    const std::lock_guard lock(mHandleMutex);
    if (mHandle == nullptr) {
        SPDLOG_TRACE("Failed to open file {} from mpq archive {}. Archive not open.", filePath, GetPath());
        return nullptr;
    }

    HANDLE fileHandle;
    bool attempt = SFileOpenFileEx(mHandle, filePath.c_str(), 0, &fileHandle);
    if (!attempt) {
        SPDLOG_TRACE("({}) Failed to open file {} from mpq archive  {}.", GetLastError(), filePath, GetPath());
        return nullptr;
    }

    auto fileToLoad = std::make_shared<File>();
    DWORD fileSize = SFileGetFileSize(fileHandle, 0);
    if (fileSize == 0) {
        SPDLOG_TRACE("({}) Failed to load file {}; filesize 0", GetLastError(), filePath, GetPath());
        SFileCloseFile(fileHandle);
        return nullptr;
    }
    DWORD readBytes;
    fileToLoad->Buffer = std::make_shared<std::vector<char>>(fileSize);
    bool readFileSuccess = SFileReadFile(fileHandle, fileToLoad->Buffer->data(), fileSize, &readBytes, NULL);

    if (!readFileSuccess) {
        SPDLOG_ERROR("({}) Failed to read file {} from mpq archive {}", GetLastError(), filePath, GetPath());
        bool closeFileSuccess = SFileCloseFile(fileHandle);
        if (!closeFileSuccess) {
            SPDLOG_ERROR("({}) Failed to close file {} from mpq after read failure in archive {}", GetLastError(),
                         filePath, GetPath());
        }
        return nullptr;
    }

    bool closeFileSuccess = SFileCloseFile(fileHandle);
    if (!closeFileSuccess) {
        SPDLOG_ERROR("({}) Failed to close file {} from mpq archive {}", GetLastError(), filePath, GetPath());
    }

    fileToLoad->IsLoaded = true;

    return fileToLoad;
}

std::shared_ptr<File> OtrArchive::LoadFile(uint64_t hash) {
    return Archive::LoadFile(hash);
}

bool OtrArchive::Open() {
    bool opened;
    {
        const std::lock_guard lock(mHandleMutex);
        opened = SFileOpenArchive(GetPath().c_str(), 0, MPQ_OPEN_READ_ONLY, &mHandle);
        if (!opened) {
            mHandle = nullptr;
        }
    }
    if (opened) {
        SPDLOG_INFO("Opened mpq file \"{}\"", GetPath());
    } else {
        SPDLOG_ERROR("Failed to load mpq file \"{}\"", GetPath());
        return false;
    }

    // Generate the file list by reading the list file.
    // This can also be done via the StormLib API, but this was copied from the LUS1.x implementation in GenerateCrcMap.
    auto listFile = LoadFile("(listfile)");

    // Use std::string_view to avoid unnecessary string copies
    std::vector<std::string_view> lines =
        StringHelper::Split(std::string_view(listFile->Buffer->data(), listFile->Buffer->size()), "\n");

    for (size_t i = 0; i < lines.size(); i++) {
        // Use std::string_view to avoid unnecessary string copies
        std::string_view line = lines[i].substr(0, lines[i].length() - 1); // Trim \r
        std::string lineStr = std::string(line);

        IndexFile(lineStr);
    }

    return opened;
}

bool OtrArchive::Close() {
    const std::lock_guard lock(mHandleMutex);
    if (!mHandle) {
        return true;
    }
    if (!SFileCloseArchive(mHandle)) {
        if (auto logger = spdlog::default_logger()) {
            SPDLOG_LOGGER_ERROR(logger, "({}) Failed to close mpq {}", GetLastError(), mHandle);
        }
        return false;
    }
    mHandle = nullptr;
    return true;
}

bool OtrArchive::WriteFile(const std::string& filename, const std::vector<uint8_t>& data) {
    SPDLOG_INFO("otr does not support WriteFile, please use an o2r instead");
    return false;
}

} // namespace Ship

#endif // INCLUDE_MPQ_SUPPORT
