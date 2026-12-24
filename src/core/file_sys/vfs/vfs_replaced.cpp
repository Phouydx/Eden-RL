// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>
#include "core/file_sys/vfs/vfs_replaced.h"

namespace FileSys {

ReplacedSubdirectory::ReplacedSubdirectory(VirtualDir base_, std::string name,
                                           VirtualDir replacement_)
    : base{std::move(base_)}, replaced{std::move(name)}, replacement{std::move(replacement_)} {}

ReplacedSubdirectory::~ReplacedSubdirectory() = default;

std::vector<VirtualDir> ReplacedSubdirectory::GetSubdirectories() const {
    auto directories = base->GetSubdirectories();
    for (auto& directory : directories) {
        if (directory->GetName() == replaced) {
            directory = replacement;
        }
    }
    return directories;
}

std::vector<VirtualFile> ReplacedSubdirectory::GetFiles() const {
    return base->GetFiles();
}

bool ReplacedSubdirectory::IsWritable() const {
    return base->IsWritable();
}

bool ReplacedSubdirectory::IsReadable() const {
    return base->IsReadable();
}

std::string ReplacedSubdirectory::GetName() const {
    return base->GetName();
}

VirtualDir ReplacedSubdirectory::GetParentDirectory() const {
    return base->GetParentDirectory();
}

VirtualDir ReplacedSubdirectory::CreateSubdirectory(std::string_view name) {
    return base->CreateSubdirectory(name);
}

VirtualFile ReplacedSubdirectory::CreateFile(std::string_view name) {
    return base->CreateFile(name);
}

bool ReplacedSubdirectory::DeleteSubdirectory(std::string_view name) {
    return base->DeleteSubdirectory(name);
}

bool ReplacedSubdirectory::DeleteSubdirectoryRecursive(std::string_view name) {
    return base->DeleteSubdirectoryRecursive(name);
}

bool ReplacedSubdirectory::CleanSubdirectoryRecursive(std::string_view name) {
    return base->CleanSubdirectoryRecursive(name);
}

bool ReplacedSubdirectory::DeleteFile(std::string_view name) {
    return base->DeleteFile(name);
}

bool ReplacedSubdirectory::Rename(std::string_view name) {
    return base->Rename(name);
}

std::string ReplacedSubdirectory::GetFullPath() const {
    return base->GetFullPath();
}

} // namespace FileSys
