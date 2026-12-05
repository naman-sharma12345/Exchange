#include "kx/win/shared_section.hpp"

#include "kx/win/error.hpp"
#include "kx/win/names.hpp"

#include <cstdint>
#include <stdexcept>
#include <utility>

namespace kx::win {

SharedSection SharedSection::create(std::string_view name, std::size_t size) {
    return make(name, size, Mode::Create);
}

SharedSection SharedSection::open(std::string_view name) {
    return make(name, 0, Mode::Open);
}

SharedSection SharedSection::create_or_open(std::string_view name, std::size_t size) {
    return make(name, size, Mode::CreateOrOpen);
}

SharedSection SharedSection::make(std::string_view name, std::size_t size, Mode mode) {
    const std::wstring wname = object_name(ObjectKind::Section, name);
    SharedSection s;
    s.name_ = std::string(name);

    if (mode == Mode::Open) {
        s.mapping_.reset(::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, wname.c_str()));
        if (!s.mapping_) {
            throw_last_error("OpenFileMapping(" + s.name_ + ")");
        }
    } else {
        if (size == 0) {
            throw std::invalid_argument("SharedSection size must be > 0");
        }
        const auto size64 = static_cast<std::uint64_t>(size);
        s.mapping_.reset(::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                              static_cast<DWORD>(size64 >> 32),
                                              static_cast<DWORD>(size64 & 0xFFFFFFFFULL), wname.c_str()));
        const DWORD err = ::GetLastError();  // read before anything else can overwrite it
        if (!s.mapping_) {
            throw_error("CreateFileMapping(" + s.name_ + ")", err);
        }
        const bool existed = (err == ERROR_ALREADY_EXISTS);
        if (existed && mode == Mode::Create) {
            throw_error("CreateFileMapping(" + s.name_ + ")", ERROR_ALREADY_EXISTS);
        }
        s.created_ = !existed;
    }

    s.view_ = ::MapViewOfFile(s.mapping_.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (s.view_ == nullptr) {
        throw_last_error("MapViewOfFile(" + s.name_ + ")");
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(s.view_, &mbi, sizeof(mbi)) == 0) {
        throw_last_error("VirtualQuery(" + s.name_ + ")");
    }
    s.size_ = mbi.RegionSize;
    if (mode != Mode::Open && s.size_ < size) {
        // An existing section with the same name but a smaller size: refuse rather than overrun.
        throw std::runtime_error("SharedSection " + s.name_ + " exists with a smaller size");
    }
    return s;
}

SharedSection::~SharedSection() {
    unmap();
}

SharedSection::SharedSection(SharedSection&& other) noexcept
    : mapping_(std::move(other.mapping_)),
      view_(std::exchange(other.view_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      created_(std::exchange(other.created_, false)),
      name_(std::move(other.name_)) {}

SharedSection& SharedSection::operator=(SharedSection&& other) noexcept {
    if (this != &other) {
        unmap();
        mapping_ = std::move(other.mapping_);
        view_ = std::exchange(other.view_, nullptr);
        size_ = std::exchange(other.size_, 0);
        created_ = std::exchange(other.created_, false);
        name_ = std::move(other.name_);
    }
    return *this;
}

void SharedSection::unmap() noexcept {
    if (view_ != nullptr) {
        ::UnmapViewOfFile(view_);
        view_ = nullptr;
    }
}

}  // namespace kx::win
