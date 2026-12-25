#include "engine/package.h"

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <stdexcept>
#ifdef __vita__
#include <mutex>
#include <unordered_map>
#endif

namespace dx {
    bool iequals(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); i++) {
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    }

    Object::Object(const Package& package, std::vector<Property> properties, size_t nativeOffset)
        : owner(package)
        , props(std::move(properties))
        , nativeStart(nativeOffset)
    {
    }

    const std::vector<Property>& Object::properties() const
    {
        return props;
    }

    const Property* Object::find(std::string_view name, int32_t arrayIndex) const
    {
        for (const Property& property : props) {
            if (property.arrayIndex == arrayIndex && iequals(property.name, name)) {
                return &property;
            }
        }
        return nullptr;
    }

    Reader Object::valueReader(const Property& property) const
    {
        return Reader(owner.data(), property.offset);
    }

    std::optional<uint8_t> Object::byteValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Byte) {
            return std::nullopt;
        }
        return valueReader(*property).u8();
    }

    std::optional<int32_t> Object::intValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Int) {
            return std::nullopt;
        }
        return valueReader(*property).i32();
    }

    std::optional<float> Object::floatValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Float) {
            return std::nullopt;
        }
        return valueReader(*property).f32();
    }

    std::optional<bool> Object::boolValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Bool) {
            return std::nullopt;
        }
        return property->boolValue;
    }

    std::optional<int32_t> Object::objectValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || (property->type != PropertyType::Object && property->type != PropertyType::Class)) {
            return std::nullopt;
        }
        return valueReader(*property).index();
    }

    std::optional<std::string> Object::nameValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Name) {
            return std::nullopt;
        }
        return owner.nameAt(valueReader(*property).index());
    }

    std::optional<std::array<float, 3>> Object::vectorValue(std::string_view name, int32_t arrayIndex) const
    {
        const Property* property = find(name, arrayIndex);
        if (!property || property->type != PropertyType::Struct || property->size != 12) {
            return std::nullopt;
        }
        Reader reader = valueReader(*property);
        std::array<float, 3> value {};
        value[0] = reader.f32();
        value[1] = reader.f32();
        value[2] = reader.f32();
        return value;
    }

    Reader Object::native() const
    {
        return Reader(owner.data(), nativeStart);
    }

#ifdef __vita__
    namespace {
        constexpr size_t VitaResidentThreshold = 6 * 1024 * 1024; // Keeps DeusEx.u (5.1MB) & DeusExItems.u (5.6MB) resident
        constexpr size_t VitaFdSlots = 48;
        constexpr size_t VitaPageSize = 64 * 1024;
        constexpr size_t VitaPageCount = 192; // 12 MB global LRU page cache (4x fewer storage syscalls)

        struct FdSlot {
            uint32_t fileId = 0;
            SceUID fd = -1;
            uint64_t use = 0;
        };

        struct PageSlot {
            uint64_t key = 0;
            uint32_t validBytes = 0;
            uint64_t use = 0;
            uint8_t data[VitaPageSize];
        };

        struct PageCache {
            std::mutex mutex;
            FdSlot fds[VitaFdSlots];
            std::vector<PageSlot> pages;
            std::unordered_map<uint64_t, size_t> index;
            uint64_t fdTick = 0;
            uint64_t pageTick = 0;
            size_t clockHand = 0;

            PageCache()
            {
                pages.resize(VitaPageCount);
                index.reserve(VitaPageCount * 2);
            }

            SceUID openFd(uint32_t fileId, const std::string& path)
            {
                fdTick++;
                for (FdSlot& slot : fds) {
                    if (slot.fd >= 0 && slot.fileId == fileId) {
                        slot.use = fdTick;
                        return slot.fd;
                    }
                }
                size_t victim = 0;
                for (size_t i = 0; i < VitaFdSlots; i++) {
                    if (fds[i].fd < 0) {
                        victim = i;
                        break;
                    }
                    if (fds[i].use < fds[victim].use) {
                        victim = i;
                    }
                }
                if (fds[victim].fd >= 0) {
                    sceIoClose(fds[victim].fd);
                    fds[victim].fd = -1;
                }
                SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
                if (fd < 0) {
                    throw std::runtime_error("cannot open package " + path);
                }
                fds[victim].fileId = fileId;
                fds[victim].fd = fd;
                fds[victim].use = fdTick;
                return fd;
            }

            const PageSlot& getPage(uint32_t fileId, const std::string& path, uint32_t pageIdx)
            {
                uint64_t key = (static_cast<uint64_t>(fileId) << 32) | static_cast<uint64_t>(pageIdx);
                pageTick++;
                auto it = index.find(key);
                if (it != index.end()) {
                    PageSlot& slot = pages[it->second];
                    slot.use = pageTick;
                    return slot;
                }
                // Evict least-recently-used among a small sample (fast O(1) clock/2-way)
                size_t victim = clockHand;
                clockHand = (clockHand + 1) % VitaPageCount;
                for (size_t probe = 0; probe < 4; probe++) {
                    size_t cand = (victim + probe) % VitaPageCount;
                    if (pages[cand].validBytes == 0) {
                        victim = cand;
                        break;
                    }
                    if (pages[cand].use < pages[victim].use) {
                        victim = cand;
                    }
                }
                PageSlot& slot = pages[victim];
                if (slot.validBytes > 0) {
                    index.erase(slot.key);
                }
                SceUID fd = openFd(fileId, path);
                SceOff off = static_cast<SceOff>(pageIdx) * static_cast<SceOff>(VitaPageSize);
                int r = sceIoPread(fd, slot.data, VitaPageSize, off);
                if (r <= 0) {
                    slot.validBytes = 0;
                    throw std::runtime_error("cannot read package " + path);
                }
                slot.key = key;
                slot.validBytes = static_cast<uint32_t>(r);
                slot.use = pageTick;
                index.emplace(key, victim);
                return slot;
            }
        };

        PageCache& pageCache()
        {
            static PageCache instance;
            return instance;
        }

        uint32_t nextFileId()
        {
            static uint32_t counter = 1;
            return counter++;
        }
    }

    void Package::readRange(size_t offset, void* out, size_t size) const
    {
        if (size == 0) {
            return;
        }
        if (!bytes.empty()) {
            if (offset > bytes.size() || bytes.size() - offset < size) {
                throw std::runtime_error("read past end of package " + packageName);
            }
            std::memcpy(out, bytes.data() + offset, size);
            return;
        }
        if (offset > fileSize || fileSize - offset < size) {
            throw std::runtime_error("read past end of package " + packageName);
        }
        uint8_t* dst = static_cast<uint8_t*>(out);
        PageCache& cache = pageCache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        // Large contiguous reads bypass the 64KB page cache to avoid polluting it with textures/audio
        if (size >= VitaPageSize * 2) {
            SceUID fd = cache.openFd(fileId, filePath);
            size_t done = 0;
            while (done < size) {
                int r = sceIoPread(fd, dst + done, size - done, static_cast<SceOff>(offset + done));
                if (r <= 0) {
                    throw std::runtime_error("cannot read package " + filePath);
                }
                done += static_cast<size_t>(r);
            }
            return;
        }
        size_t done = 0;
        while (done < size) {
            size_t cur = offset + done;
            uint32_t pageIdx = static_cast<uint32_t>(cur / VitaPageSize);
            size_t inPage = cur % VitaPageSize;
            const PageSlot& page = cache.getPage(fileId, filePath, pageIdx);
            if (inPage >= page.validBytes) {
                throw std::runtime_error("read past end of package " + filePath);
            }
            size_t take = std::min(size - done, static_cast<size_t>(page.validBytes) - inPage);
            std::memcpy(dst + done, page.data + inPage, take);
            done += take;
        }
    }

    std::vector<uint8_t> Package::readSlice(size_t offset, size_t size) const
    {
        std::vector<uint8_t> out(size);
        readRange(offset, out.data(), size);
        return out;
    }
#endif

    Package::Package(const std::filesystem::path& path)
        : packageName(path.stem().string())
    {
#ifdef __vita__
        filePath = path.string();
        fileId = nextFileId();
        SceIoStat st {};
        if (sceIoGetstat(filePath.c_str(), &st) < 0 || st.st_size < 36) {
            throw std::runtime_error("cannot open package " + filePath);
        }
        fileSize = static_cast<size_t>(st.st_size);
        std::string ext = path.extension().string();
        bool isScriptPkg = (ext == ".u" || ext == ".U");
        if (isScriptPkg && fileSize <= VitaResidentThreshold) {
            bytes.resize(fileSize);
            SceUID fd = sceIoOpen(filePath.c_str(), SCE_O_RDONLY, 0);
            if (fd < 0) {
                throw std::runtime_error("cannot open package " + filePath);
            }
            size_t done = 0;
            while (done < fileSize) {
                int r = sceIoRead(fd, bytes.data() + done, fileSize - done);
                if (r <= 0) {
                    sceIoClose(fd);
                    throw std::runtime_error("cannot read package " + filePath);
                }
                done += static_cast<size_t>(r);
            }
            sceIoClose(fd);
            Reader reader(bytes, 0);
            if (reader.u32() != 0x9E2A83C1) {
                throw std::runtime_error("not an unreal package: " + filePath);
            }
            fileVersion = static_cast<uint16_t>(reader.i16());
            licenseeMode = static_cast<uint16_t>(reader.i16());
            if (fileVersion < 61 || fileVersion > 69) {
                throw std::runtime_error("unsupported package version in " + filePath);
            }
            reader.u32();
            uint32_t nameCount = reader.u32();
            uint32_t nameOffset = reader.u32();
            uint32_t exportCount = reader.u32();
            uint32_t exportOffset = reader.u32();
            uint32_t importCount = reader.u32();
            uint32_t importOffset = reader.u32();

            reader.seek(nameOffset);
            nameTable.reserve(nameCount);
            for (uint32_t i = 0; i < nameCount; i++) {
                NameEntry entry;
                if (fileVersion < 64) {
                    for (uint8_t c = reader.u8(); c != 0; c = reader.u8()) {
                        entry.name.push_back(static_cast<char>(c));
                    }
                } else {
                    entry.name = reader.string();
                }
                entry.flags = reader.u32();
                nameTable.push_back(std::move(entry));
            }

            reader.seek(exportOffset);
            exportTable.reserve(exportCount);
            for (uint32_t i = 0; i < exportCount; i++) {
                ExportEntry entry;
                entry.classRef = reader.index();
                entry.superRef = reader.index();
                entry.outer = reader.i32();
                entry.name = reader.index();
                entry.flags = reader.u32();
                entry.size = reader.index();
                if (entry.size > 0) {
                    entry.offset = reader.index();
                }
                exportTable.push_back(entry);
            }

            reader.seek(importOffset);
            importTable.reserve(importCount);
            for (uint32_t i = 0; i < importCount; i++) {
                ImportEntry entry;
                entry.classPackage = reader.index();
                entry.className = reader.index();
                entry.outer = reader.i32();
                entry.name = reader.index();
                importTable.push_back(entry);
            }
            return;
        }
        std::vector<uint8_t> headerBuf = readSlice(0, std::min<size_t>(64, fileSize));
        Reader reader(headerBuf, 0);
#else
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            throw std::runtime_error("cannot open package " + path.string());
        }
        bytes.resize(static_cast<size_t>(std::filesystem::file_size(path)));
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!file) {
            throw std::runtime_error("cannot read package " + path.string());
        }

        Reader reader(bytes, 0);
#endif
        if (reader.u32() != 0x9E2A83C1) {
            throw std::runtime_error("not an unreal package: " + path.string());
        }
        fileVersion = static_cast<uint16_t>(reader.i16());
        licenseeMode = static_cast<uint16_t>(reader.i16());
        if (fileVersion < 61 || fileVersion > 69) {
            throw std::runtime_error("unsupported package version in " + path.string());
        }
        reader.u32();
        uint32_t nameCount = reader.u32();
        uint32_t nameOffset = reader.u32();
        uint32_t exportCount = reader.u32();
        uint32_t exportOffset = reader.u32();
        uint32_t importCount = reader.u32();
        uint32_t importOffset = reader.u32();

#ifdef __vita__
        auto parseTable = [&](uint32_t tableOffset, size_t estBytes, auto&& parseFn) {
            size_t avail = tableOffset < fileSize ? fileSize - tableOffset : 0;
            size_t chunk = std::min(avail, std::max<size_t>(estBytes, 4096));
            while (true) {
                std::vector<uint8_t> buf = readSlice(tableOffset, chunk);
                Reader r(buf, 0, tableOffset);
                try {
                    parseFn(r);
                    return;
                } catch (const std::exception&) {
                    if (chunk >= avail) {
                        throw;
                    }
                    chunk = std::min(avail, chunk * 2);
                }
            }
        };

        parseTable(nameOffset, static_cast<size_t>(nameCount) * 48 + 256, [&](Reader& r) {
            nameTable.clear();
            nameTable.reserve(nameCount);
            for (uint32_t i = 0; i < nameCount; i++) {
                NameEntry entry;
                if (fileVersion < 64) {
                    for (uint8_t c = r.u8(); c != 0; c = r.u8()) {
                        entry.name.push_back(static_cast<char>(c));
                    }
                } else {
                    entry.name = r.string();
                }
                entry.flags = r.u32();
                nameTable.push_back(std::move(entry));
            }
        });

        parseTable(exportOffset, static_cast<size_t>(exportCount) * 32 + 256, [&](Reader& r) {
            exportTable.clear();
            exportTable.reserve(exportCount);
            for (uint32_t i = 0; i < exportCount; i++) {
                ExportEntry entry;
                entry.classRef = r.index();
                entry.superRef = r.index();
                entry.outer = r.i32();
                entry.name = r.index();
                entry.flags = r.u32();
                entry.size = r.index();
                if (entry.size > 0) {
                    entry.offset = r.index();
                }
                exportTable.push_back(entry);
            }
        });

        parseTable(importOffset, static_cast<size_t>(importCount) * 20 + 256, [&](Reader& r) {
            importTable.clear();
            importTable.reserve(importCount);
            for (uint32_t i = 0; i < importCount; i++) {
                ImportEntry entry;
                entry.classPackage = r.index();
                entry.className = r.index();
                entry.outer = r.i32();
                entry.name = r.index();
                importTable.push_back(entry);
            }
        });
#else
        reader.seek(nameOffset);
        nameTable.reserve(nameCount);
        for (uint32_t i = 0; i < nameCount; i++) {
            NameEntry entry;
            if (fileVersion < 64) {
                for (uint8_t c = reader.u8(); c != 0; c = reader.u8()) {
                    entry.name.push_back(static_cast<char>(c));
                }
            } else {
                entry.name = reader.string();
            }
            entry.flags = reader.u32();
            nameTable.push_back(std::move(entry));
        }

        reader.seek(exportOffset);
        exportTable.reserve(exportCount);
        for (uint32_t i = 0; i < exportCount; i++) {
            ExportEntry entry;
            entry.classRef = reader.index();
            entry.superRef = reader.index();
            entry.outer = reader.i32();
            entry.name = reader.index();
            entry.flags = reader.u32();
            entry.size = reader.index();
            if (entry.size > 0) {
                entry.offset = reader.index();
            }
            exportTable.push_back(entry);
        }

        reader.seek(importOffset);
        importTable.reserve(importCount);
        for (uint32_t i = 0; i < importCount; i++) {
            ImportEntry entry;
            entry.classPackage = reader.index();
            entry.className = reader.index();
            entry.outer = reader.i32();
            entry.name = reader.index();
            importTable.push_back(entry);
        }
#endif
    }

    const std::string& Package::name() const
    {
        return packageName;
    }

    uint16_t Package::version() const
    {
        return fileVersion;
    }

    uint16_t Package::licensee() const
    {
        return licenseeMode;
    }

    const std::vector<NameEntry>& Package::names() const
    {
        return nameTable;
    }

    const std::vector<ImportEntry>& Package::imports() const
    {
        return importTable;
    }

    const std::vector<ExportEntry>& Package::exports() const
    {
        return exportTable;
    }

    std::span<const uint8_t> Package::data() const
    {
        return bytes;
    }

    void Package::releaseBytes()
    {
        bytes.clear();
        bytes.shrink_to_fit();
    }

    const std::string& Package::nameAt(int32_t index) const
    {
        if (index < 0 || static_cast<size_t>(index) >= nameTable.size()) {
            throw std::runtime_error("name index out of range in " + packageName);
        }
        return nameTable[static_cast<size_t>(index)].name;
    }

    const ImportEntry& Package::importAt(int32_t ref) const
    {
        if (ref >= 0 || static_cast<size_t>(-ref) > importTable.size()) {
            throw std::runtime_error("import reference out of range in " + packageName);
        }
        return importTable[static_cast<size_t>(-ref - 1)];
    }

    const ExportEntry& Package::exportAt(int32_t ref) const
    {
        if (ref <= 0 || static_cast<size_t>(ref) > exportTable.size()) {
            throw std::runtime_error("export reference out of range in " + packageName);
        }
        return exportTable[static_cast<size_t>(ref - 1)];
    }

    std::string Package::objectName(int32_t ref) const
    {
        if (ref == 0) {
            return "None";
        }
        if (ref < 0) {
            return nameAt(importAt(ref).name);
        }
        return nameAt(exportAt(ref).name);
    }

    std::string Package::classOf(int32_t ref) const
    {
        if (ref < 0) {
            return nameAt(importAt(ref).className);
        }
        const ExportEntry& entry = exportAt(ref);
        if (entry.classRef == 0) {
            return "Class";
        }
        return objectName(entry.classRef);
    }

    std::string Package::groupOf(int32_t ref) const
    {
        std::vector<std::string> parts;
        int32_t outer = ref < 0 ? importAt(ref).outer : exportAt(ref).outer;
        while (outer != 0) {
            parts.push_back(objectName(outer));
            outer = outer < 0 ? importAt(outer).outer : exportAt(outer).outer;
        }
        if (ref < 0 && !parts.empty()) {
            parts.pop_back();
        }
        std::string group;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            if (!group.empty()) {
                group += '.';
            }
            group += *it;
        }
        return group;
    }

    int32_t Package::findExport(std::string_view className, std::string_view objectName) const
    {
        for (size_t i = 0; i < exportTable.size(); i++) {
            int32_t ref = static_cast<int32_t>(i + 1);
            if (iequals(nameAt(exportTable[i].name), objectName) && iequals(classOf(ref), className)) {
                return ref;
            }
        }
        return 0;
    }

    Object Package::load(int32_t ref) const
    {
        const ExportEntry& entry = exportAt(ref);
        if (entry.size <= 0) {
            return Object(*this, {}, static_cast<size_t>(entry.offset));
        }

        Reader reader(bytes, static_cast<size_t>(entry.offset));
        if (entry.flags & RF_HasStack) {
            int32_t node = reader.index();
            reader.index();
            reader.u64();
            reader.i32();
            if (node != 0) {
                reader.index();
            }
        }

        std::vector<Property> properties;
        if (entry.classRef != 0) {
            while (true) {
                std::string propertyName = nameAt(reader.index());
                if (iequals(propertyName, "None")) {
                    break;
                }

                Property property;
                property.name = std::move(propertyName);
                uint8_t info = reader.u8();
                property.type = static_cast<PropertyType>(info & 0x0f);
                if (property.type == PropertyType::Struct) {
                    property.structName = nameAt(reader.index());
                }

                switch ((info >> 4) & 0x07) {
                case 0:
                    property.size = 1;
                    break;
                case 1:
                    property.size = 2;
                    break;
                case 2:
                    property.size = 4;
                    break;
                case 3:
                    property.size = 12;
                    break;
                case 4:
                    property.size = 16;
                    break;
                case 5:
                    property.size = reader.u8();
                    break;
                case 6:
                    property.size = static_cast<uint16_t>(reader.i16());
                    break;
                default:
                    property.size = reader.u32();
                    break;
                }

                bool infoBit = (info & 0x80) != 0;
                if (property.type == PropertyType::Bool) {
                    property.boolValue = infoBit;
                    property.size = 0;
                } else if (infoBit) {
                    uint8_t byte1 = reader.u8();
                    if ((byte1 & 0xc0) == 0xc0) {
                        uint8_t byte2 = reader.u8();
                        uint8_t byte3 = reader.u8();
                        uint8_t byte4 = reader.u8();
                        property.arrayIndex = ((byte1 & 0x3f) << 24) | (byte2 << 16) | (byte3 << 8) | byte4;
                    } else if (byte1 & 0x80) {
                        uint8_t byte2 = reader.u8();
                        property.arrayIndex = ((byte1 & 0x7f) << 8) | byte2;
                    } else {
                        property.arrayIndex = byte1;
                    }
                }

                property.offset = reader.tell();
                reader.skip(property.size);
                properties.push_back(std::move(property));
            }
        }

        return Object(*this, std::move(properties), reader.tell());
    }
}
