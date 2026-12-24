// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include <QByteArray>
#include <QDialog>
#include <QTimer>

#include "core/memory/memory_editor.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace Core {
class System;
}

/// Finds values in the running game's memory, changes or freezes them, and saves them as cheats
class CheatEditor final : public QDialog {
    Q_OBJECT

public:
    explicit CheatEditor(Core::System& system, QWidget* parent = nullptr);
    ~CheatEditor() override;

    /// Before the game's memory goes away: stops a search that is running
    void OnGameStopping();
    void OnGameStarted();

signals:
    /// The cheat files were read again. `added` is the name of a cheat to turn on, or empty.
    void CheatsReloaded(const QString& added);

private:
    /// A value the user keeps
    struct Entry {
        QString name;
        u64 address{};
        Core::Memory::ValueType type{};
        bool frozen{};
        Core::Memory::ValueBits frozen_value{};
        /// Finds the address again after a restart
        std::optional<Core::Memory::PointerPath> path;
        /// The address is from another run and nothing says where the value is now
        bool lost{};
    };

    QWidget* BuildSearchTab();
    QWidget* BuildPointerTab();
    QWidget* BuildSavedPanel();

    [[nodiscard]] std::optional<Core::Memory::GameMemoryInfo> RunningGame() const;
    void Refresh();
    void OnGameChanged(const std::optional<Core::Memory::GameMemoryInfo>& now);
    void UpdateButtons();
    void UpdateCompareChoices();

    /// Runs work on another thread, then done on this one
    void RunTask(const QString& what, std::function<void()> work, std::function<void()> done);
    void StopTask();

    void Scan();
    void NewSearch();
    void UndoSearch();
    void ShowResults();
    void AddSelectedResults();
    void AddAddress();
    void Follow(Entry& entry);
    void AddEntry(u64 address, Core::Memory::ValueType type);

    void ShowEntries();
    void OnEntryEdited(int row, int column);
    void RemoveSelectedEntries();
    void SendFrozen();
    [[nodiscard]] int SelectedEntry() const;

    void FindPointersToEntry();
    void KeepMatchingPointers();
    void UseSelectedPointer();
    void ShowPointers();

    /// The kept values and pointers of a game are remembered in a file until it is played again
    [[nodiscard]] QString KeptFile() const;
    void LoadKept();
    void StoreKept();

    void SaveAsCheat();
    void ReloadFiles();
    void OpenFolder();

    [[nodiscard]] std::optional<Core::Memory::ValueBits> ReadValue(
        u64 address, Core::Memory::ValueType type) const;
    [[nodiscard]] QString Location(u64 address) const;
    void Warn(const QString& text);

    Core::System& system;
    std::optional<Core::Memory::GameMemoryInfo> game;
    /// The game and build everything below belongs to; kept while the game is closed
    std::optional<Core::Memory::GameMemoryInfo> last_game;

    QTimer refresh_timer;
    std::thread worker;
    bool busy{};
    bool stopping{};
    Core::Memory::ScanProgress progress;
    Core::Memory::ValueSearch search;
    Core::Memory::ScanStatus scan_status{};
    std::vector<Core::Memory::FoundPlace> results;
    std::vector<Entry> entries;
    /// What the file of kept values holds
    QByteArray stored;
    Core::Memory::PointerSearchResult pointers;
    /// Written by the search while it runs
    Core::Memory::PointerSearchResult found_pointers;

    QLabel* game_label{};
    QComboBox* type_box{};
    QComboBox* compare_box{};
    QLineEdit* value_edit{};
    QPushButton* scan_button{};
    QPushButton* undo_button{};
    QPushButton* new_button{};
    QPushButton* add_button{};
    QLabel* status_label{};
    QProgressBar* progress_bar{};
    QPushButton* cancel_button{};
    QTableWidget* result_table{};

    QSpinBox* depth_box{};
    QComboBox* offset_box{};
    QPushButton* find_pointers_button{};
    QPushButton* keep_pointers_button{};
    QPushButton* use_pointer_button{};
    QTableWidget* pointer_table{};

    QTableWidget* entry_table{};
    QPushButton* add_address_button{};
    QPushButton* remove_button{};
    QPushButton* save_button{};
    QPushButton* reload_button{};
    QPushButton* folder_button{};
};
