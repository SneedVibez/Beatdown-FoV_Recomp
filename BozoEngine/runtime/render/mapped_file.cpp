// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

#include "bozo/render/mapped_file.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace bozo::render
{
    MappedFile &MappedFile::operator=(MappedFile &&other) noexcept
    {
        if (this != &other)
        {
            close();
            m_data = other.m_data;
            m_size = other.m_size;
            m_file = other.m_file;
            m_mapping = other.m_mapping;
            other.m_data = nullptr;
            other.m_size = 0;
            other.m_file = other.m_mapping = nullptr;
        }
        return *this;
    }

    bool MappedFile::open(const std::string &path)
    {
        close();
#if defined(_WIN32)
        const int wide = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (wide <= 0)
            return false;
        std::wstring name(static_cast<size_t>(wide), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, name.data(), wide);
        const HANDLE file = CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size))
        {
            CloseHandle(file);
            return false;
        }
        m_file = file;
        m_size = static_cast<size_t>(size.QuadPart);
        if (m_size == 0)
            return true;
        const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping)
        {
            close();
            return false;
        }
        m_mapping = mapping;
        m_data = static_cast<const uint8_t *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        if (!m_data)
        {
            close();
            return false;
        }
        return true;
#else
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return false;
        struct stat st{};
        if (fstat(fd, &st) != 0)
        {
            ::close(fd);
            return false;
        }
        m_size = static_cast<size_t>(st.st_size);
        if (m_size != 0)
        {
            void *p = mmap(nullptr, m_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p == MAP_FAILED)
            {
                ::close(fd);
                m_size = 0;
                return false;
            }
            m_data = static_cast<const uint8_t *>(p);
        }
        ::close(fd); // the mapping stays valid without the descriptor
        return true;
#endif
    }

    void MappedFile::close()
    {
#if defined(_WIN32)
        if (m_data)
            UnmapViewOfFile(m_data);
        if (m_mapping)
            CloseHandle(static_cast<HANDLE>(m_mapping));
        if (m_file)
            CloseHandle(static_cast<HANDLE>(m_file));
#else
        if (m_data)
            munmap(const_cast<uint8_t *>(m_data), m_size);
#endif
        m_data = nullptr;
        m_size = 0;
        m_file = m_mapping = nullptr;
    }
}
