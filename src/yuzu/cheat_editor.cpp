// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <set>
#include <utility>

#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "core/core.h"
#include "core/memory/cheat_parser.h"
#include "yuzu/cheat_editor.h"

using namespace Core::Memory;

namespace {

/// The mod folder the editor's cheats are saved in
constexpr char CheatFolder[] = "Live Cheat Editor";
constexpr int MaxPointerDepth = 7;
constexpr std::size_t MaxResultRows = 500;
/// The choice in the list of types that searches for several at once
constexpr u32 AnyNumber = 0xFFFFFFFF;

enum ResultColumn { ResultLocation, ResultType, ResultValue, ResultColumnCount };
enum EntryColumn {
    EntryFreeze,
    EntryName,
    EntryLocation,
    EntryType,
    EntryValue,
    EntryColumnCount
};
enum PointerColumn { PointerPathColumn, PointerLeadsTo, PointerValue, PointerColumnCount };

class GameSource final : public MemorySource {
public:
    GameSource(Core::System& system_, u64 session_) : system{system_}, session{session_} {}

    bool Read(u64 address, void* data, std::size_t size) override {
        return system.ReadGameMemory(session, address, data, size);
    }

private:
    Core::System& system;
    u64 session;
};

QString Hex(u64 value) {
    return QStringLiteral("0x") + QString::number(value, 16).toUpper();
}

std::optional<u64> FromHex(const QJsonValue& value) {
    bool ok = false;
    const u64 number = value.toString().toULongLong(&ok, 16);
    return ok ? std::make_optional(number) : std::nullopt;
}

QJsonObject ToJson(const PointerPath& path) {
    QJsonArray offsets;
    for (const u32 offset : path.offsets) {
        offsets.append(Hex(offset));
    }
    return {{QStringLiteral("main"), Hex(path.main_offset)}, {QStringLiteral("offsets"), offsets}};
}

std::optional<PointerPath> PathFromJson(const QJsonValue& value, const GameMemoryInfo& game) {
    const auto object = value.toObject();
    const auto main_offset = FromHex(object[QStringLiteral("main")]);
    const auto offsets = object[QStringLiteral("offsets")].toArray();
    // (No offsets: the value is in the main module itself)
    if (!main_offset || *main_offset >= game.main.size || offsets.size() > MaxPointerDepth) {
        return std::nullopt;
    }
    PointerPath path{*main_offset, {}, game.pointer_size};
    for (const auto& item : offsets) {
        const auto offset = FromHex(item);
        if (!offset || *offset > 0xFFFFFFFF) {
            return std::nullopt;
        }
        path.offsets.push_back(static_cast<u32>(*offset));
    }
    return path;
}

QTableWidgetItem* ReadOnlyItem(const QString& text) {
    auto* item = new QTableWidgetItem(text);
    item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
    return item;
}

QTableWidget* MakeTable(const QStringList& headers, QAbstractItemView::SelectionMode selection) {
    auto* table = new QTableWidget(0, static_cast<int>(headers.size()));
    table->setHorizontalHeaderLabels(headers);
    table->verticalHeader()->hide();
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(selection);
    table->horizontalHeader()->setStretchLastSection(true);
    return table;
}

std::set<int> SelectedRows(const QTableWidget& table) {
    std::set<int> rows;
    for (const auto& index : table.selectionModel()->selectedRows()) {
        rows.insert(index.row());
    }
    return rows;
}

QString TypeName(ValueType type) {
    switch (type) {
    case ValueType::U8:
        return QObject::tr("8-bit");
    case ValueType::S8:
        return QObject::tr("8-bit signed");
    case ValueType::U16:
        return QObject::tr("16-bit");
    case ValueType::S16:
        return QObject::tr("16-bit signed");
    case ValueType::U32:
        return QObject::tr("32-bit");
    case ValueType::S32:
        return QObject::tr("32-bit signed");
    case ValueType::U64:
        return QObject::tr("64-bit");
    case ValueType::S64:
        return QObject::tr("64-bit signed");
    case ValueType::F32:
        return QObject::tr("Float");
    case ValueType::F64:
        return QObject::tr("Double");
    }
    return {};
}

constexpr ValueType AllTypes[]{ValueType::S32, ValueType::F32, ValueType::S16, ValueType::U8,
                               ValueType::U32, ValueType::U16, ValueType::S8,  ValueType::U64,
                               ValueType::S64, ValueType::F64};

QComboBox* MakeTypeBox() {
    auto* box = new QComboBox;
    for (const auto type : AllTypes) {
        box->addItem(TypeName(type), static_cast<u32>(type));
    }
    return box;
}

} // Anonymous namespace

CheatEditor::CheatEditor(Core::System& system_, QWidget* parent)
    : QDialog(parent), system{system_},
      search{Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "cheat_editor"} {
    setWindowTitle(tr("Live Cheat Editor"));
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint);
    resize(760, 720);

    game_label = new QLabel;
    auto* tabs = new QTabWidget;
    tabs->addTab(BuildSearchTab(), tr("Search"));
    tabs->addTab(BuildPointerTab(), tr("Pointers"));

    status_label = new QLabel;
    status_label->setWordWrap(true);
    progress_bar = new QProgressBar;
    progress_bar->setRange(0, 1000);
    cancel_button = new QPushButton(tr("Cancel"));
    connect(cancel_button, &QPushButton::clicked, this, [this] { progress.cancel = true; });
    auto* status_row = new QHBoxLayout;
    status_row->addWidget(status_label, 1);
    status_row->addWidget(progress_bar);
    status_row->addWidget(cancel_button);

    auto* splitter = new QSplitter(Qt::Vertical);
    splitter->addWidget(tabs);
    splitter->addWidget(BuildSavedPanel());
    splitter->setChildrenCollapsible(false);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(game_label);
    layout->addWidget(splitter, 1);
    layout->addLayout(status_row);

    // Enter in a field must not press an unrelated button
    for (auto* button : findChildren<QPushButton*>()) {
        button->setAutoDefault(false);
    }

    UpdateCompareChoices();
    OnGameChanged(RunningGame());
    connect(&refresh_timer, &QTimer::timeout, this, &CheatEditor::Refresh);
    refresh_timer.start(200);
}

CheatEditor::~CheatEditor() {
    StopTask();
    if (game) {
        system.SetFrozenValues(game->session, {});
    }
}

QWidget* CheatEditor::BuildSearchTab() {
    auto* tab = new QWidget;
    type_box = MakeTypeBox();
    type_box->insertItem(0, tr("Any number"), AnyNumber);
    type_box->setCurrentIndex(0);
    type_box->setToolTip(tr("How the game stores the value. \"Any number\" looks for the usual "
                            "ways at once: 32-bit, 16-bit, Float and Double. Choose 8-bit or "
                            "64-bit yourself if it finds nothing."));
    compare_box = new QComboBox;
    value_edit = new QLineEdit;
    value_edit->setPlaceholderText(tr("Value"));
    scan_button = new QPushButton;
    undo_button = new QPushButton(tr("Undo"));
    undo_button->setToolTip(tr("Back to the places found before the last search"));
    new_button = new QPushButton(tr("New search"));
    add_button = new QPushButton(tr("Keep selected"));
    add_button->setToolTip(tr("Adds the selected places to the list below"));

    auto* row = new QHBoxLayout;
    row->addWidget(type_box);
    row->addWidget(compare_box);
    row->addWidget(value_edit, 1);
    row->addWidget(scan_button);
    row->addWidget(undo_button);
    row->addWidget(new_button);

    result_table =
        MakeTable({tr("Place"), tr("Type"), tr("Value now")}, QAbstractItemView::ExtendedSelection);
    result_table->setColumnWidth(ResultLocation, 260);

    auto* layout = new QVBoxLayout(tab);
    layout->addLayout(row);
    layout->addWidget(result_table, 1);
    layout->addWidget(add_button, 0, Qt::AlignLeft);

    connect(scan_button, &QPushButton::clicked, this, &CheatEditor::Scan);
    connect(value_edit, &QLineEdit::returnPressed, this, &CheatEditor::Scan);
    connect(undo_button, &QPushButton::clicked, this, &CheatEditor::UndoSearch);
    connect(new_button, &QPushButton::clicked, this, &CheatEditor::NewSearch);
    connect(add_button, &QPushButton::clicked, this, &CheatEditor::AddSelectedResults);
    connect(compare_box, &QComboBox::currentIndexChanged, this, &CheatEditor::UpdateButtons);
    connect(result_table, &QTableWidget::cellDoubleClicked, this,
            &CheatEditor::AddSelectedResults);
    connect(result_table, &QTableWidget::itemSelectionChanged, this, &CheatEditor::UpdateButtons);
    return tab;
}

QWidget* CheatEditor::BuildPointerTab() {
    auto* tab = new QWidget;
    auto* help = new QLabel(
        tr("Games move values around each time they start. A pointer finds the value again.\n"
           "1. Select a value in the list below and find its pointers.\n"
           "2. Stop the game and start it again. Then search for the value again and keep it.\n"
           "3. Select it, then keep only the pointers that lead to it. Repeat until few are left.\n"
           "4. Use one of them for the value, then save it as a cheat."));
    help->setWordWrap(true);
    depth_box = new QSpinBox;
    depth_box->setRange(1, MaxPointerDepth);
    depth_box->setValue(4);
    depth_box->setToolTip(tr("How many pointers to follow. Each one takes another pass."));
    offset_box = new QComboBox;
    for (const u32 offset : {0x400U, 0x1000U, 0x2000U, 0x4000U}) {
        offset_box->addItem(Hex(offset), offset);
    }
    offset_box->setCurrentIndex(1);
    offset_box->setToolTip(tr("How far past a pointer the next place may be"));
    find_pointers_button = new QPushButton(tr("Find pointers to selected value"));
    keep_pointers_button = new QPushButton(tr("Keep those leading to selected value"));
    use_pointer_button = new QPushButton(tr("Use for selected value"));

    auto* row = new QHBoxLayout;
    row->addWidget(new QLabel(tr("Depth")));
    row->addWidget(depth_box);
    row->addWidget(new QLabel(tr("Largest offset")));
    row->addWidget(offset_box);
    row->addWidget(find_pointers_button);
    row->addStretch(1);
    auto* actions = new QHBoxLayout;
    actions->addWidget(keep_pointers_button);
    actions->addWidget(use_pointer_button);
    actions->addStretch(1);

    pointer_table = MakeTable({tr("Pointer"), tr("Leads to"), tr("Value now")},
                              QAbstractItemView::SingleSelection);
    pointer_table->setColumnWidth(PointerPathColumn, 340);
    pointer_table->setColumnWidth(PointerLeadsTo, 180);

    auto* layout = new QVBoxLayout(tab);
    layout->addWidget(help);
    layout->addLayout(row);
    layout->addWidget(pointer_table, 1);
    layout->addLayout(actions);

    connect(find_pointers_button, &QPushButton::clicked, this, &CheatEditor::FindPointersToEntry);
    connect(keep_pointers_button, &QPushButton::clicked, this, &CheatEditor::KeepMatchingPointers);
    connect(use_pointer_button, &QPushButton::clicked, this, &CheatEditor::UseSelectedPointer);
    connect(pointer_table, &QTableWidget::itemSelectionChanged, this, &CheatEditor::UpdateButtons);
    return tab;
}

QWidget* CheatEditor::BuildSavedPanel() {
    auto* panel = new QWidget;
    entry_table = MakeTable({tr("Freeze"), tr("Name"), tr("Place"), tr("Type"), tr("Value")},
                            QAbstractItemView::ExtendedSelection);
    entry_table->setColumnWidth(EntryFreeze, 60);
    entry_table->setColumnWidth(EntryName, 190);
    entry_table->setColumnWidth(EntryLocation, 220);
    entry_table->setToolTip(tr("Double-click a name or value to change it"));
    add_address_button = new QPushButton(tr("Add address..."));
    remove_button = new QPushButton(tr("Remove"));
    save_button = new QPushButton(tr("Save as cheat..."));
    reload_button = new QPushButton(tr("Reload cheat files"));
    reload_button->setToolTip(tr("Reads this game's cheat files again without restarting it"));
    folder_button = new QPushButton(tr("Open cheat folder"));

    auto* row = new QHBoxLayout;
    row->addWidget(add_address_button);
    row->addWidget(remove_button);
    row->addWidget(save_button);
    row->addStretch(1);
    row->addWidget(reload_button);
    row->addWidget(folder_button);

    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(new QLabel(tr("Kept values")));
    layout->addWidget(entry_table, 1);
    layout->addLayout(row);

    connect(entry_table, &QTableWidget::cellChanged, this, &CheatEditor::OnEntryEdited);
    connect(entry_table, &QTableWidget::itemSelectionChanged, this, &CheatEditor::UpdateButtons);
    connect(add_address_button, &QPushButton::clicked, this, &CheatEditor::AddAddress);
    connect(remove_button, &QPushButton::clicked, this, &CheatEditor::RemoveSelectedEntries);
    connect(save_button, &QPushButton::clicked, this, &CheatEditor::SaveAsCheat);
    connect(reload_button, &QPushButton::clicked, this, &CheatEditor::ReloadFiles);
    connect(folder_button, &QPushButton::clicked, this, &CheatEditor::OpenFolder);
    return panel;
}

void CheatEditor::Warn(const QString& text) {
    QMessageBox::warning(this, windowTitle(), text);
}

std::optional<ValueBits> CheatEditor::ReadValue(u64 address, ValueType type) const {
    ValueBits bits = 0;
    if (!game || !system.ReadGameMemory(game->session, address, &bits, ValueSize(type))) {
        return std::nullopt;
    }
    return bits;
}

QString CheatEditor::Location(u64 address) const {
    if (game && address >= game->main.base && address - game->main.base < game->main.size) {
        return QStringLiteral("main+") + Hex(address - game->main.base);
    }
    if (game && address >= game->heap.base && address - game->heap.base < game->heap.size) {
        return QStringLiteral("heap+") + Hex(address - game->heap.base);
    }
    return Hex(address);
}

// The running game

std::optional<GameMemoryInfo> CheatEditor::RunningGame() const {
    // (The memory outlives the click on Stop for a moment)
    return stopping ? std::nullopt : system.GetGameMemoryInfo();
}

void CheatEditor::OnGameStarted() {
    stopping = false;
}

void CheatEditor::OnGameStopping() {
    stopping = true;
    StopTask();
    OnGameChanged(std::nullopt);
}

void CheatEditor::OnGameChanged(const std::optional<GameMemoryInfo>& now) {
    StopTask();
    search.Reset();
    results.clear();
    game = now;
    if (game) {
        const bool same_build = last_game && last_game->title_id == game->title_id &&
                                last_game->build_id == game->build_id;
        if (!same_build) {
            last_game = game;
            LoadKept();
        } else if (last_game->session != game->session) {
            // Places in the main module and pointers still say where a value is
            for (auto& entry : entries) {
                // Not frozen again unasked: writing while the game starts can upset it
                entry.frozen = false;
                if (entry.path) {
                    continue;
                }
                const u64 offset = entry.address - last_game->main.base;
                if (entry.address >= last_game->main.base && offset < last_game->main.size) {
                    entry.address = game->main.base + offset;
                } else {
                    entry.lost = true;
                }
            }
        }
        last_game = game;
        const auto build = Common::HexToString(game->build_id, true).substr(0, 16);
        game_label->setText(tr("Game %1, build %2")
                                .arg(game->title_id, 16, 16, QLatin1Char('0'))
                                .arg(QString::fromStdString(build)));
        status_label->setText(tr("Search for a value you can see in the game."));
    } else {
        game_label->setText(tr("No game is running"));
        status_label->setText(tr("Start a game to search its memory."));
    }
    UpdateCompareChoices();
    ShowResults();
    ShowPointers();
    ShowEntries();
}

void CheatEditor::Refresh() {
    const auto now = RunningGame();
    if (now.has_value() != game.has_value() || (now && now->session != game->session)) {
        OnGameChanged(now);
    }
    if (busy) {
        const u64 total = std::max<u64>(progress.total, 1);
        const u64 part = std::min<u64>(progress.done * 1000 / total, 1000);
        progress_bar->setValue(
            static_cast<int>((progress.part * 1000 + part) / std::max<u32>(progress.parts, 1)));
    }
    if (!game) {
        return;
    }

    if (!isVisible()) {
        return;
    }
    GameSource source{system, game->session};
    for (auto& entry : entries) {
        Follow(entry);
    }

    const auto value_text = [this](u64 address, ValueType type) {
        const auto bits = ReadValue(address, type);
        return bits ? QString::fromStdString(FormatValue(type, *bits)) : QStringLiteral("?");
    };
    if (!busy) {
        for (int row = 0; row < result_table->rowCount(); ++row) {
            const auto& place = results[static_cast<std::size_t>(row)];
            result_table->item(row, ResultValue)->setText(value_text(place.address, place.type));
        }
        const int selected = SelectedEntry();
        const auto type = selected >= 0 ? entries[static_cast<std::size_t>(selected)].type
                                        : ValueType::S32;
        for (int row = 0; row < pointer_table->rowCount(); ++row) {
            const auto address = ResolvePointer(source, game->main.base,
                                                pointers.paths[static_cast<std::size_t>(row)]);
            pointer_table->item(row, PointerLeadsTo)
                ->setText(address ? Location(*address) : tr("nothing now"));
            pointer_table->item(row, PointerValue)
                ->setText(address ? value_text(*address, type) : QString{});
        }
    }
    // (Not under the user's cursor while they type in the table)
    const auto* focus = QApplication::focusWidget();
    if (focus && focus != entry_table->viewport() &&
        entry_table->viewport()->isAncestorOf(focus)) {
        return;
    }
    const QSignalBlocker blocker{entry_table};
    for (int row = 0; row < entry_table->rowCount(); ++row) {
        const auto& entry = entries[static_cast<std::size_t>(row)];
        entry_table->item(row, EntryLocation)
            ->setText(entry.lost ? tr("lost, search again") : Location(entry.address));
        entry_table->item(row, EntryValue)
            ->setText(entry.lost ? QStringLiteral("?") : value_text(entry.address, entry.type));
    }
}

void CheatEditor::UpdateButtons() {
    const bool ready = game.has_value() && !busy;
    const auto compare = static_cast<ScanCompare>(compare_box->currentData().toUInt());
    const int selected = SelectedEntry();
    const bool selected_known =
        selected >= 0 && !entries[static_cast<std::size_t>(selected)].lost;
    type_box->setEnabled(ready && !search.Active());
    compare_box->setEnabled(ready);
    value_edit->setEnabled(ready && NeedsValue(compare));
    scan_button->setEnabled(ready);
    // (The search belongs to the other thread while busy)
    if (!busy) {
        scan_button->setText(search.Active() ? tr("Next search") : tr("First search"));
    }
    undo_button->setEnabled(ready && search.CanUndo());
    new_button->setEnabled(ready && search.Active());
    add_button->setEnabled(ready && !SelectedRows(*result_table).empty());
    find_pointers_button->setEnabled(ready && selected_known);
    keep_pointers_button->setEnabled(ready && selected_known && !pointers.paths.empty());
    use_pointer_button->setEnabled(ready && selected >= 0 && !SelectedRows(*pointer_table).empty());
    add_address_button->setEnabled(ready);
    remove_button->setEnabled(!SelectedRows(*entry_table).empty());
    save_button->setEnabled(ready && selected_known);
    reload_button->setEnabled(game.has_value());
    folder_button->setEnabled(last_game.has_value());
    progress_bar->setVisible(busy);
    cancel_button->setVisible(busy);
}

void CheatEditor::RunTask(const QString& what, std::function<void()> work,
                          std::function<void()> done) {
    busy = true;
    progress.cancel = false;
    progress.done = 0;
    progress.total = 0;
    progress.part = 0;
    progress.parts = 1;
    progress_bar->setValue(0);
    status_label->setText(what);
    UpdateButtons();
    worker = std::thread([this, work = std::move(work), done = std::move(done)] {
        work();
        QMetaObject::invokeMethod(
            this,
            [this, done] {
                if (!busy) {
                    return; // stopped in the meantime
                }
                worker.join();
                busy = false;
                done();
                UpdateButtons();
            },
            Qt::QueuedConnection);
    });
}

void CheatEditor::StopTask() {
    if (!busy) {
        return;
    }
    progress.cancel = true;
    worker.join();
    // The task's own call is still queued
    QCoreApplication::removePostedEvents(this, QEvent::MetaCall);
    busy = false;
}

// Searching

void CheatEditor::UpdateCompareChoices() {
    const QSignalBlocker blocker{compare_box};
    compare_box->clear();
    const auto add = [this](const QString& name, ScanCompare compare) {
        compare_box->addItem(name, static_cast<u32>(compare));
    };
    add(tr("Equal to"), ScanCompare::Equal);
    if (search.Active()) {
        add(tr("Decreased"), ScanCompare::Decreased);
        add(tr("Increased"), ScanCompare::Increased);
        add(tr("Changed"), ScanCompare::Changed);
        add(tr("Not changed"), ScanCompare::Unchanged);
        add(tr("Decreased by"), ScanCompare::DecreasedBy);
        add(tr("Increased by"), ScanCompare::IncreasedBy);
    } else {
        add(tr("Unknown value"), ScanCompare::Unknown);
    }
    add(tr("Greater than"), ScanCompare::GreaterThan);
    add(tr("Less than"), ScanCompare::LessThan);
    add(tr("Not equal to"), ScanCompare::NotEqual);
    UpdateButtons();
}

void CheatEditor::Scan() {
    if (!game || busy) {
        return;
    }
    const bool first = !search.Active();
    const auto compare = static_cast<ScanCompare>(compare_box->currentData().toUInt());
    std::vector<ValueType> types = search.Types();
    if (first) {
        if (const u32 choice = type_box->currentData().toUInt(); choice == AnyNumber) {
            types.assign(ValueSearch::AnyNumber.begin(), ValueSearch::AnyNumber.end());
        } else {
            types = {static_cast<ValueType>(choice)};
        }
    }
    const std::string typed = value_edit->text().toStdString();
    if (!ValueSearch::Fits(types, compare, typed)) {
        status_label->setText(types.size() == 1 ? tr("\"%1\" is not a %2 value.")
                                                      .arg(value_edit->text(), TypeName(types[0]))
                                                : tr("\"%1\" is not a number.")
                                                      .arg(value_edit->text()));
        return;
    }
    const u64 session = game->session;
    auto regions =
        first ? system.GetGameMemoryRegions(session) : std::vector<MemoryRegionExtents>{};
    RunTask(
        first ? tr("Searching the game's memory...") : tr("Checking the places found..."),
        [this, first, types, compare, typed, session, regions = std::move(regions)] {
            GameSource source{system, session};
            scan_status = first ? search.First(source, regions, types, compare, typed, progress)
                                : search.Next(source, compare, typed, progress);
        },
        [this, first] {
            switch (scan_status) {
            case ScanStatus::Ok:
                if (first) {
                    UpdateCompareChoices();
                }
                status_label->setText(
                    search.Count() == 0 ? tr("Nothing left. Undo the last search, or start a "
                                             "new one; another type may fit better.")
                                        : tr("Places found: %L1. Change the value in the game, then "
                                             "search again.")
                                              .arg(search.Count()));
                break;
            case ScanStatus::Cancelled:
                status_label->setText(tr("Cancelled."));
                break;
            case ScanStatus::GameGone:
                status_label->setText(tr("The game's memory could not be read."));
                break;
            case ScanStatus::DiskFull:
                status_label->setText(
                    tr("There is not enough free disk space to remember every value. Search for "
                       "an exact value, or free some space."));
                break;
            }
            ShowResults();
        });
}

void CheatEditor::NewSearch() {
    search.Reset();
    status_label->setText(tr("Search for a value you can see in the game."));
    UpdateCompareChoices();
    ShowResults();
}

void CheatEditor::UndoSearch() {
    if (busy || !search.CanUndo()) {
        return;
    }
    search.Undo();
    status_label->setText(
        tr("Back to the search before. Places found: %L1.").arg(search.Count()));
    ShowResults();
}

void CheatEditor::ShowResults() {
    results = search.Results(MaxResultRows);
    result_table->setRowCount(0);
    result_table->setRowCount(static_cast<int>(results.size()));
    for (std::size_t i = 0; i < results.size(); ++i) {
        const int row = static_cast<int>(i);
        result_table->setItem(row, ResultLocation, ReadOnlyItem(Location(results[i].address)));
        result_table->setItem(row, ResultType, ReadOnlyItem(TypeName(results[i].type)));
        result_table->setItem(row, ResultValue, ReadOnlyItem({}));
    }
    UpdateButtons();
}

void CheatEditor::AddSelectedResults() {
    if (busy) {
        return;
    }
    for (const int row : SelectedRows(*result_table)) {
        const auto& place = results[static_cast<std::size_t>(row)];
        AddEntry(place.address, place.type);
    }
    ShowEntries();
}

// Kept values

void CheatEditor::Follow(Entry& entry) {
    // Pointers can lead somewhere else at any time (another area, another weapon)
    if (game && entry.path) {
        GameSource source{system, game->session};
        const auto address = ResolvePointer(source, game->main.base, *entry.path);
        entry.lost = !address;
        entry.address = address.value_or(entry.address);
    }
}

void CheatEditor::AddEntry(u64 address, ValueType type) {
    const bool known = std::any_of(entries.begin(), entries.end(), [&](const Entry& entry) {
        return entry.address == address && entry.type == type && !entry.lost;
    });
    if (!known) {
        entries.push_back(
            {tr("Value %1").arg(entries.size() + 1), address, type, false, 0, std::nullopt, false});
    }
}

void CheatEditor::AddAddress() {
    QDialog dialog{this};
    dialog.setWindowTitle(tr("Add address"));
    auto* region = new QComboBox;
    region->addItem(QStringLiteral("main+"));
    region->addItem(QStringLiteral("heap+"));
    region->addItem(tr("Absolute"));
    auto* address_edit = new QLineEdit;
    address_edit->setPlaceholderText(tr("Hexadecimal"));
    auto* type = MakeTypeBox();
    auto* add = new QPushButton(tr("Add"));
    add->setDefault(true);
    auto* form = new QFormLayout(&dialog);
    form->addRow(tr("From"), region);
    form->addRow(tr("Address"), address_edit);
    form->addRow(tr("Type"), type);
    form->addRow(add);
    connect(add, &QPushButton::clicked, &dialog, &QDialog::accept);
    if (dialog.exec() != QDialog::Accepted || !game) {
        return;
    }
    bool ok = false;
    u64 address = address_edit->text().trimmed().toULongLong(&ok, 16);
    if (region->currentIndex() == 0) {
        address += game->main.base;
    } else if (region->currentIndex() == 1) {
        address += game->heap.base;
    }
    const auto value_type = static_cast<ValueType>(type->currentData().toUInt());
    if (!ok || !ReadValue(address, value_type)) {
        Warn(tr("The game has no memory at that address."));
        return;
    }
    AddEntry(address, value_type);
    ShowEntries();
}

void CheatEditor::ShowEntries() {
    {
        const QSignalBlocker blocker{entry_table};
        const auto selected = SelectedRows(*entry_table);
        entry_table->setRowCount(0);
        entry_table->setRowCount(static_cast<int>(entries.size()));
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
            const int row = static_cast<int>(i);
            auto* freeze = ReadOnlyItem({});
            freeze->setFlags(freeze->flags() | Qt::ItemIsUserCheckable);
            freeze->setCheckState(entry.frozen ? Qt::Checked : Qt::Unchecked);
            entry_table->setItem(row, EntryFreeze, freeze);
            entry_table->setItem(row, EntryName, new QTableWidgetItem(entry.name));
            auto* location = ReadOnlyItem({});
            if (entry.path) {
                location->setToolTip(QString::fromStdString(FormatPointer(*entry.path)));
            }
            entry_table->setItem(row, EntryLocation, location);
            entry_table->setItem(row, EntryType, ReadOnlyItem(TypeName(entry.type)));
            entry_table->setItem(row, EntryValue, new QTableWidgetItem);
        }
        if (selected.size() == 1 && *selected.begin() < entry_table->rowCount()) {
            entry_table->selectRow(*selected.begin());
        }
    }
    SendFrozen();
    StoreKept();
    UpdateButtons();
}

int CheatEditor::SelectedEntry() const {
    const auto rows = SelectedRows(*entry_table);
    // (While the game changes, the table can still show the rows of the one before)
    return rows.size() == 1 && *rows.begin() < static_cast<int>(entries.size()) ? *rows.begin()
                                                                                : -1;
}

void CheatEditor::OnEntryEdited(int row, int column) {
    auto& entry = entries[static_cast<std::size_t>(row)];
    const auto* item = entry_table->item(row, column);
    if (column == EntryName) {
        entry.name = item->text();
        StoreKept();
        return;
    }
    Follow(entry);
    if (!game || entry.lost) {
        ShowEntries();
        return;
    }
    if (column == EntryFreeze) {
        const auto value = ReadValue(entry.address, entry.type);
        entry.frozen = item->checkState() == Qt::Checked && value;
        entry.frozen_value = value.value_or(0);
        SendFrozen();
    } else if (column == EntryValue) {
        const auto value = ParseValue(entry.type, item->text().toStdString());
        if (!value) {
            status_label->setText(
                tr("\"%1\" is not a %2 value.").arg(item->text(), TypeName(entry.type)));
            return;
        }
        entry.frozen_value = *value;
        SendFrozen();
        const bool written = system.WriteGameMemory(game->session, entry.address, &*value,
                                                    ValueSize(entry.type));
        status_label->setText(
            written ? tr("Changed %1.").arg(entry.name)
                    : tr("The game has no memory there any more. Search for the value again."));
    }
}

void CheatEditor::RemoveSelectedEntries() {
    const auto rows = SelectedRows(*entry_table);
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
        entries.erase(entries.begin() + *it);
    }
    entry_table->clearSelection();
    ShowEntries();
}

void CheatEditor::SendFrozen() {
    if (!game) {
        return;
    }
    std::vector<FrozenValue> frozen;
    for (const auto& entry : entries) {
        // (The engine follows a pointer itself, and waits while it leads nowhere)
        if (entry.frozen && (entry.path || !entry.lost)) {
            frozen.push_back({entry.address, entry.path, static_cast<u32>(ValueSize(entry.type)),
                              entry.frozen_value});
        }
    }
    system.SetFrozenValues(game->session, std::move(frozen));
}

// Pointers

void CheatEditor::FindPointersToEntry() {
    const int row = SelectedEntry();
    if (!game || busy || row < 0) {
        return;
    }
    PointerSearchOptions options;
    options.pointer_size = game->pointer_size;
    options.max_depth = static_cast<u32>(depth_box->value());
    options.max_offset = offset_box->currentData().toUInt();
    RunTask(
        tr("Looking for pointers..."),
        [this, options, info = *game, target = entries[static_cast<std::size_t>(row)].address,
         regions = system.GetGameMemoryRegions(game->session)] {
            GameSource source{system, info.session};
            found_pointers = FindPointers(source, regions, info.main, target, options, progress);
        },
        [this] {
            const auto count = found_pointers.paths.size();
            if (found_pointers.status == ScanStatus::Cancelled) {
                status_label->setText(tr("Cancelled."));
            } else if (found_pointers.status != ScanStatus::Ok) {
                status_label->setText(tr("The game's memory could not be read."));
            } else if (count == 0) {
                status_label->setText(
                    tr("No pointers found. Try a greater depth or a larger offset."));
            } else {
                status_label->setText(
                    tr("Pointers found: %1%2. Stop and start the game, then "
                       "see which ones still work.")
                        .arg(count)
                        .arg(found_pointers.truncated ? tr(" (there are more)") : QString{}));
            }
            // (Otherwise the list from before stays: narrowing it takes restarts)
            if (found_pointers.status == ScanStatus::Ok && count != 0) {
                pointers = std::move(found_pointers);
            }
            found_pointers = {};
            ShowPointers();
        });
}

void CheatEditor::KeepMatchingPointers() {
    const int row = SelectedEntry();
    if (!game || busy || row < 0) {
        return;
    }
    GameSource source{system, game->session};
    const u64 target = entries[static_cast<std::size_t>(row)].address;
    const auto leads_there = [&](const PointerPath& path) {
        return ResolvePointer(source, game->main.base, path) == target;
    };
    if (std::none_of(pointers.paths.begin(), pointers.paths.end(), leads_there)) {
        status_label->setText(tr("None of these pointers lead to that value, so they were left as "
                                 "they are. Search for pointers again."));
        return;
    }
    std::erase_if(pointers.paths, [&](const auto& path) { return !leads_there(path); });
    status_label->setText(tr("Pointers left: %1.").arg(pointers.paths.size()));
    ShowPointers();
}

void CheatEditor::ShowPointers() {
    pointer_table->setRowCount(0);
    pointer_table->setRowCount(static_cast<int>(pointers.paths.size()));
    for (std::size_t i = 0; i < pointers.paths.size(); ++i) {
        const int row = static_cast<int>(i);
        pointer_table->setItem(
            row, PointerPathColumn,
            ReadOnlyItem(QString::fromStdString(FormatPointer(pointers.paths[i]))));
        pointer_table->setItem(row, PointerLeadsTo, ReadOnlyItem({}));
        pointer_table->setItem(row, PointerValue, ReadOnlyItem({}));
    }
    StoreKept();
    UpdateButtons();
}

void CheatEditor::UseSelectedPointer() {
    const int row = SelectedEntry();
    const auto selected = SelectedRows(*pointer_table);
    if (!game || busy || row < 0 || selected.empty()) {
        return;
    }
    auto& entry = entries[static_cast<std::size_t>(row)];
    const auto& path = pointers.paths[static_cast<std::size_t>(*selected.begin())];
    GameSource source{system, game->session};
    const auto address = ResolvePointer(source, game->main.base, path);
    if (!address) {
        Warn(tr("That pointer leads nowhere at the moment."));
        return;
    }
    entry.path = path;
    entry.address = *address;
    entry.lost = false;
    status_label->setText(tr("%1 now follows this pointer.").arg(entry.name));
    ShowEntries();
}

// Remembering kept values

QString CheatEditor::KeptFile() const {
    const auto build = Common::HexToString(last_game->build_id, true).substr(0, 16);
    const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "cheat_editor" /
                      fmt::format("{:016X}_{}.json", last_game->title_id, build);
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

void CheatEditor::LoadKept() {
    entries.clear();
    pointers = {};
    stored.clear();
    QFile file{KeptFile()};
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QByteArray text = file.readAll();
    file.close();
    const auto document = QJsonDocument::fromJson(text);
    if (!document.isObject()) {
        // Kept aside, so that a damaged file can still be repaired by hand
        QFile::remove(KeptFile() + QStringLiteral(".bad"));
        QFile::rename(KeptFile(), KeptFile() + QStringLiteral(".bad"));
        return;
    }
    stored = text;
    const auto root = document.object();
    for (const auto& item : root[QStringLiteral("values")].toArray()) {
        const auto object = item.toObject();
        const int type = object[QStringLiteral("type")].toInt(-1);
        if (type < 0 || type > static_cast<int>(ValueType::F64)) {
            continue;
        }
        Entry entry{.name = object[QStringLiteral("name")].toString(),
                    .type = static_cast<ValueType>(type)};
        const auto place = FromHex(object[QStringLiteral("place")]);
        entry.path = PathFromJson(object[QStringLiteral("pointer")], *last_game);
        if (!entry.path && place && *place < last_game->main.size) {
            entry.address = last_game->main.base + *place;
        } else {
            // (A pointer is followed on the next refresh)
            entry.lost = true;
        }
        entries.push_back(std::move(entry));
    }
    for (const auto& item : root[QStringLiteral("pointers")].toArray()) {
        if (auto path = PathFromJson(item, *last_game)) {
            pointers.paths.push_back(std::move(*path));
        }
    }
}

void CheatEditor::StoreKept() {
    if (!last_game) {
        return;
    }
    QJsonArray values;
    for (const auto& entry : entries) {
        QJsonObject object{{QStringLiteral("name"), entry.name},
                           {QStringLiteral("type"), static_cast<int>(entry.type)}};
        const u64 offset = entry.address - last_game->main.base;
        if (entry.path) {
            object[QStringLiteral("pointer")] = ToJson(*entry.path);
        } else if (!entry.lost && entry.address >= last_game->main.base &&
                   offset < last_game->main.size) {
            object[QStringLiteral("place")] = Hex(offset);
        }
        values.append(object);
    }
    QJsonArray paths;
    for (const auto& path : pointers.paths) {
        paths.append(ToJson(path));
    }
    const QByteArray text =
        values.isEmpty() && paths.isEmpty()
            ? QByteArray{}
            : QJsonDocument{QJsonObject{{QStringLiteral("values"), values},
                                        {QStringLiteral("pointers"), paths}}}
                  .toJson(QJsonDocument::Compact);
    if (text == stored) {
        return;
    }
    const QString path = KeptFile();
    if (text.isEmpty()) {
        QFile::remove(path);
        stored = text;
        return;
    }
    QDir{}.mkpath(QFileInfo{path}.path());
    QSaveFile file{path};
    if (file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit()) {
        stored = text;
    }
}

// Cheat files

void CheatEditor::SaveAsCheat() {
    const int row = SelectedEntry();
    if (!game || busy || row < 0) {
        return;
    }
    // (Copies: the game can stop while a dialog is open)
    const Entry entry = entries[static_cast<std::size_t>(row)];
    const GameMemoryInfo info = *game;
    const auto value =
        entry.frozen ? std::make_optional(entry.frozen_value) : ReadValue(entry.address, entry.type);
    if (!value) {
        Warn(tr("The value can't be read right now."));
        return;
    }

    std::optional<std::string> code;
    if (entry.path) {
        code = PointerCheat(*entry.path, entry.type, *value);
    } else if (entry.address >= info.main.base && entry.address - info.main.base < info.main.size) {
        code = StaticCheat(CheatRegion::Main, entry.address - info.main.base, entry.type, *value);
    } else if (entry.address >= info.heap.base && entry.address - info.heap.base < info.heap.size) {
        if (QMessageBox::question(
                this, windowTitle(),
                tr("This value has no pointer, so the cheat may write to the wrong place after "
                   "the game restarts, which can crash the game or damage a save.\n\nFind a "
                   "pointer in the Pointers tab first, or save it anyway?"),
                QMessageBox::Save | QMessageBox::Cancel,
                QMessageBox::Cancel) != QMessageBox::Save) {
            return;
        }
        code = StaticCheat(CheatRegion::Heap, entry.address - info.heap.base, entry.type, *value);
    }
    if (!code) {
        Warn(tr("Cheats can't reach this place on their own. Find a pointer to it first."));
        return;
    }

    bool accepted = false;
    const QString wanted = QInputDialog::getText(
        this, tr("Save as cheat"),
        tr("The cheat holds the value at %1. Name:")
            .arg(QString::fromStdString(FormatValue(entry.type, *value))),
        QLineEdit::Normal, entry.name, &accepted);
    if (!accepted) {
        return;
    }

    const auto directory = Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir) /
                           fmt::format("{:016X}", info.title_id) / CheatFolder / "cheats";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    const auto file_path = [&](bool upper) {
        return directory / (Common::HexToString(info.build_id, upper).substr(0, 16) + ".txt");
    };
    // Only one of the two spellings is loaded: a new file must not hide one that is there
    const bool lower =
        !std::filesystem::exists(file_path(true), error) &&
        std::filesystem::exists(file_path(false), error);
    const auto path = file_path(!lower);
    const QString file_name = QString::fromStdString(Common::FS::PathToUTF8String(path));
    std::string text;
    if (QFile file{file_name}; file.exists()) {
        if (!file.open(QIODevice::ReadOnly)) {
            Warn(tr("Can't read %1").arg(file_name));
            return;
        }
        const QByteArray bytes = file.readAll();
        if (file.error() != QFileDevice::NoError || bytes.size() != file.size()) {
            Warn(tr("Can't read %1").arg(file_name));
            return;
        }
        text = bytes.toStdString();
    }
    // (Unique among the other mods' cheats and groups too, so the states can't mix)
    std::string taken = text;
    for (const auto& cheat : system.GetRuntimeCheats()) {
        taken += "[" + cheat.name + "]";
    }
    const std::string name = UniqueCheatName(taken, wanted.toStdString());
    const std::string updated = AppendCheat(text, name, *code);
    const TextCheatParser parser{false};
    const auto after = parser.Parse(updated);
    // (A name with no closing bracket would swallow the new cheat)
    const bool readable = std::any_of(after.menu.begin(), after.menu.end(),
                                      [&](const auto& cheat) { return cheat.name == name; });
    if (!readable || after.cheats.size() != parser.Parse(text).cheats.size() + 1) {
        Warn(tr("%1 has a mistake in it, so nothing was added. Fix or remove the file, then try "
                "again.")
                 .arg(file_name));
        return;
    }
    QSaveFile file{file_name};
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(updated.data(), static_cast<qint64>(updated.size())) !=
            static_cast<qint64>(updated.size()) ||
        !file.commit()) {
        Warn(tr("Can't write %1").arg(file_name));
        return;
    }

    const auto now = RunningGame();
    if (!now || now->session != info.session || !system.ReloadCheats()) {
        status_label->setText(tr("Saved. It loads the next time the game starts."));
        return;
    }
    emit CheatsReloaded(QString::fromStdString(name));
    const auto cheats = system.GetRuntimeCheats();
    const auto saved = std::find_if(cheats.begin(), cheats.end(), [&](const auto& cheat) {
        return cheat.type == CheatMenuEntryType::Cheat && cheat.name == name;
    });
    if (saved == cheats.end()) {
        Warn(tr("The cheat was saved, but \"%1\" is turned off in this game's Add-Ons.")
                 .arg(QString::fromLatin1(CheatFolder)));
        return;
    }
    if (!saved->enabled) {
        status_label->setText(tr("Saved. Turn it on in the Cheats menu."));
        return;
    }
    // The cheat holds the value from here on
    if (row < static_cast<int>(entries.size())) {
        entries[static_cast<std::size_t>(row)].frozen = false;
    }
    ShowEntries();
    status_label->setText(tr("Saved and turned on. Switch it off or on in the Cheats menu."));
}

void CheatEditor::ReloadFiles() {
    if (!RunningGame() || !system.ReloadCheats()) {
        return;
    }
    emit CheatsReloaded({});
    const auto cheats = system.GetRuntimeCheats();
    const auto count = std::count_if(cheats.begin(), cheats.end(), [](const auto& cheat) {
        return cheat.type == CheatMenuEntryType::Cheat;
    });
    status_label->setText(tr("Cheats loaded: %1.").arg(count));
}

void CheatEditor::OpenFolder() {
    if (!last_game) {
        return;
    }
    const auto directory = Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir) /
                           fmt::format("{:016X}", last_game->title_id);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(directory))));
}
