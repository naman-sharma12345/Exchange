#pragma once

#include "kx/win/handle.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace kx::win {

// Named, pagefile-backed shared memory (CreateFileMapping + MapViewOfFile).
// New sections are zero-filled by the kernel. The view is unmapped and the handle closed on
// destruction; the kernel frees the section when the last process closes it.
class SharedSection {
public:
    // Fails with ERROR_ALREADY_EXISTS if the name is taken.
    static SharedSection create(std::string_view name, std::size_t size);
    // Fails with ERROR_FILE_NOT_FOUND if nobody created it.
    static SharedSection open(std::string_view name);
    // Creates, or attaches to an existing one (created() tells which).
    static SharedSection create_or_open(std::string_view name, std::size_t size);

    SharedSection() noexcept = default;
    ~SharedSection();
    SharedSection(SharedSection&& other) noexcept;
    SharedSection& operator=(SharedSection&& other) noexcept;
    SharedSection(const SharedSection&) = delete;
    SharedSection& operator=(const SharedSection&) = delete;

    void* data() const noexcept { return view_; }
    template <typename T>
    T* as() const noexcept {
        return static_cast<T*>(view_);
    }
    // Mapped size, rounded up to the page size by the kernel.
    std::size_t size() const noexcept { return size_; }
    bool created() const noexcept { return created_; }
    const std::string& name() const noexcept { return name_; }
    HANDLE native() const noexcept { return mapping_.get(); }
    explicit operator bool() const noexcept { return view_ != nullptr; }

private:
    enum class Mode { Create, Open, CreateOrOpen };
    static SharedSection make(std::string_view name, std::size_t size, Mode mode);
    void unmap() noexcept;

    UniqueHandle mapping_;
    void* view_{nullptr};
    std::size_t size_{0};
    bool created_{false};
    std::string name_;
};

}  // namespace kx::win
