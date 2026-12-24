// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include "core/file_sys/vfs/vfs.h"

namespace FileSys {

// A directory that shows another directory in place of one of its subdirectories. Everything else,
// changes included, goes to the original.
class ReplacedSubdirectory final : public VfsDirectory {
public:
    explicit ReplacedSubdirectory(VirtualDir base, std::string name, VirtualDir replacement);
    ~ReplacedSubdirectory() override;

    std::vector<VirtualFile> GetFiles() const override;
    std::vector<VirtualDir> GetSubdirectories() const override;
    bool IsWritable() const override;
    bool IsReadable() const override;
    std::string GetName() const override;
    VirtualDir GetParentDirectory() const override;
    VirtualDir CreateSubdirectory(std::string_view name) override;
    VirtualFile CreateFile(std::string_view name) override;
    bool DeleteSubdirectory(std::string_view name) override;
    bool DeleteSubdirectoryRecursive(std::string_view name) override;
    bool CleanSubdirectoryRecursive(std::string_view name) override;
    bool DeleteFile(std::string_view name) override;
    bool Rename(std::string_view name) override;
    std::string GetFullPath() const override;

private:
    VirtualDir base;
    std::string replaced;
    VirtualDir replacement;
};

} // namespace FileSys
