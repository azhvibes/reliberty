// See payload.h. Windows only: the release exe is the only build with a payload.
#include "payload.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <TinySHA1.hpp>
#include <zstd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace Payload
{
    namespace
    {
        constexpr size_t kBlock = 512;

        std::string Sha1Hex(const void* data, size_t size)
        {
            sha1::SHA1 sha;
            sha.processBytes(data, size);
            sha1::SHA1::digest32_t digest;
            sha.finalize(digest);
            char hex[41];
            for (int i = 0; i < 5; i++)
                snprintf(hex + i * 8, 9, "%08x", digest[i]);
            return hex;
        }

        // A NUL-terminated (or full) ustar field.
        std::string Field(const char* field, size_t size)
        {
            return std::string(field, strnlen(field, size));
        }

        // The ustar archive, read as zstd decompresses it: a header block per entry, then the
        // file's data in 512-byte blocks; two zero blocks end it.
        class Unpacker
        {
        public:
            explicit Unpacker(fs::path root) : m_root(std::move(root)) {}

            bool Feed(const char* data, size_t size, std::string& error)
            {
                m_pending.insert(m_pending.end(), data, data + size);
                size_t used = 0;
                while (!m_end)
                {
                    if (m_remaining > 0 || m_padding > 0)
                    {
                        const size_t take = std::min(m_pending.size() - used, size_t(m_remaining + m_padding));
                        if (take == 0)
                            break;
                        const size_t bytes = std::min(take, size_t(m_remaining));
                        if (bytes > 0)
                        {
                            m_file.write(m_pending.data() + used, std::streamsize(bytes));
                            m_remaining -= bytes;
                        }
                        m_padding -= take - bytes;
                        used += take;
                        if (m_remaining == 0 && m_file.is_open())
                        {
                            m_file.close();
                            if (!m_file)
                                return Fail(error, "could not write " + m_name);
                        }
                        continue;
                    }
                    if (m_pending.size() - used < kBlock)
                        break;
                    if (!Header(m_pending.data() + used, error))
                        return false;
                    used += kBlock;
                }
                m_pending.erase(m_pending.begin(), m_pending.begin() + used);
                return true;
            }

            bool Finished() const { return m_end && m_remaining == 0 && m_padding == 0; }

        private:
            bool Fail(std::string& error, const std::string& message)
            {
                error = message;
                return false;
            }

            bool Header(const char* block, std::string& error)
            {
                if (std::all_of(block, block + kBlock, [](char c) { return c == 0; }))
                {
                    m_end = ++m_zeroBlocks >= 2;
                    return true;
                }
                if (std::string_view(block + 257, 5) != "ustar")
                    return Fail(error, "not a ustar archive");
                const std::string prefix = Field(block + 345, 155);
                m_name = (prefix.empty() ? "" : prefix + "/") + Field(block + 0, 100);
                const uint64_t size = std::strtoull(Field(block + 124, 12).c_str(), nullptr, 8);
                const char type = block[156];

                const fs::path relative = fs::path(std::u8string(m_name.begin(), m_name.end())).lexically_normal();
                if (relative.is_absolute() || relative.empty() || *relative.begin() == "..")
                    return Fail(error, "unsafe path in the archive: " + m_name);
                const fs::path path = m_root / relative;
                std::error_code ec;
                if (type == '5')
                {
                    fs::create_directories(path, ec);
                    if (ec)
                        return Fail(error, "could not create " + m_name + ": " + ec.message());
                    return true;
                }
                if (type != '0' && type != '\0')
                    return Fail(error, std::string("unexpected entry type '") + type + "' for " + m_name);
                fs::create_directories(path.parent_path(), ec);
                m_file.open(path, std::ios::binary | std::ios::trunc);
                if (!m_file)
                    return Fail(error, "could not create " + m_name);
                m_remaining = size;
                m_padding = (kBlock - size % kBlock) % kBlock;
                if (size == 0)
                    m_file.close();
                return true;
            }

            fs::path m_root;
            std::vector<char> m_pending;
            std::ofstream m_file;
            std::string m_name;
            uint64_t m_remaining = 0;
            uint64_t m_padding = 0;
            int m_zeroBlocks = 0;
            bool m_end = false;
        };

        bool Unpack(const void* data, size_t size, const fs::path& target, std::string& error)
        {
            ZSTD_DStream* stream = ZSTD_createDStream();
            ZSTD_initDStream(stream);
            Unpacker unpacker(target);
            std::vector<char> buffer(ZSTD_DStreamOutSize());
            ZSTD_inBuffer in{ data, size, 0 };
            bool ok = true;
            while (ok && in.pos < in.size)
            {
                ZSTD_outBuffer out{ buffer.data(), buffer.size(), 0 };
                const size_t result = ZSTD_decompressStream(stream, &out, &in);
                if (ZSTD_isError(result))
                {
                    error = std::string("damaged archive: ") + ZSTD_getErrorName(result);
                    ok = false;
                }
                else
                    ok = unpacker.Feed(buffer.data(), out.pos, error);
            }
            ZSTD_freeDStream(stream);
            if (ok && !unpacker.Finished())
            {
                error = "the archive ends early";
                ok = false;
            }
            return ok;
        }

        fs::path LocalAppData()
        {
            std::wstring value(MAX_PATH, L'\0');
            const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), DWORD(value.size()));
            if (length == 0 || length >= value.size())
                return {};
            value.resize(length);
            return fs::path(value);
        }
    }

    fs::path Extract(std::string& error)
    {
        HRSRC resource = FindResourceW(nullptr, L"BUNDLE", MAKEINTRESOURCEW(10)); // RT_RCDATA
        HGLOBAL loaded = resource ? LoadResource(nullptr, resource) : nullptr;
        const void* data = loaded ? LockResource(loaded) : nullptr;
        const size_t size = resource ? SizeofResource(nullptr, resource) : 0;
        if (data == nullptr || size == 0)
        {
            error = "this reliberty-builder.exe carries no engine bundle";
            return {};
        }
        const fs::path base = LocalAppData();
        if (base.empty())
        {
            error = "LOCALAPPDATA is not set";
            return {};
        }

        const std::string id = Sha1Hex(data, size).substr(0, 12);
        const fs::path root = base / "reliberty" / "builder";
        const fs::path target = root / id;
        std::error_code ec;
        // .complete is written last: a folder without it is an unpack that did not finish.
        if (fs::exists(target / ".complete", ec))
            return target;

        const fs::path temporary = root / (id + ".partial-" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(temporary, ec);
        fs::create_directories(temporary, ec);
        if (ec)
        {
            error = "could not create " + temporary.string() + ": " + ec.message();
            return {};
        }
        if (!Unpack(data, size, temporary, error))
        {
            fs::remove_all(temporary, ec);
            return {};
        }
        std::ofstream(temporary / ".complete") << id << "\n";
        fs::remove_all(target, ec);
        fs::rename(temporary, target, ec);
        if (ec)
        {
            // Another start unpacked it at the same time: use that one.
            fs::remove_all(temporary, ec);
            if (!fs::exists(target / ".complete", ec))
            {
                error = "could not move the bundle to " + target.string();
                return {};
            }
        }

        // Earlier releases' bundles (and unpacks that were interrupted): not needed any more. One
        // still in use by a running builder cannot be removed and stays until the next start.
        for (const auto& entry : fs::directory_iterator(root, ec))
        {
            if (entry.path().filename() != id && entry.path().filename().string().rfind(id + ".partial-", 0) != 0)
            {
                std::error_code ignored;
                fs::remove_all(entry.path(), ignored);
            }
        }
        return target;
    }
}
