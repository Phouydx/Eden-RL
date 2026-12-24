// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <QDialog>
#include "core/mod_translator/merge_builder.h"
#include "core/mod_translator/nso.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

// Shows which of the player's TKMM mods fit their game version, and makes Eden's own merge with
// the others converted.
class ModTranslatorDialog : public QDialog {
    Q_OBJECT

public:
    struct Paths {
        std::filesystem::path eden;
        std::filesystem::path sd_card;
        std::filesystem::path load;
    };

    // Unpacks a zip and returns the folder, or an empty text if that failed.
    using Unzip = std::function<QString(const QString&)>;

    explicit ModTranslatorDialog(QWidget* parent, Paths paths, std::string title_id,
                                 std::shared_ptr<const ModTranslator::NsoImage> game, Unzip unzip);
    ~ModTranslatorDialog() override;

    void reject() override;

private:
    void Browse(QLineEdit* line, const QString& title);
    void AddMod(const QString& folder, const QString& name);
    void LoadProfiles();
    void SaveFolders() const;
    void Start(bool check_only);
    void Show(const ModTranslator::MergeResult& result, bool check_only);
    void UpdateState();

    std::filesystem::path GameFolder() const;
    std::filesystem::path ModsFolder() const;

    Paths paths;
    std::string title_id;
    std::shared_ptr<const ModTranslator::NsoImage> game; // without mods
    std::string build_id;
    Unzip unzip;
    bool busy{};

    QLineEdit* merge_line;
    QLineEdit* library_line;
    QComboBox* profile_box;
    QTableWidget* table;
    QPlainTextEdit* notes;
    QLabel* state_label;
    QPushButton* check_button;
    QPushButton* merge_button;
    QPushButton* switch_button;
};
