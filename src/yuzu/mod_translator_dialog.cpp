// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include "core/mod_translator/translator.h"
#include "yuzu/mod_translator_dialog.h"

namespace fs = std::filesystem;
using namespace ModTranslator;

namespace {

fs::path ToPath(const QString& text) {
    return fs::path{text.trimmed().toStdU16String()};
}

QString ToText(const fs::path& path) {
    return QDir::toNativeSeparators(QString::fromStdU16String(path.u16string()));
}

QString DefaultLibrary() {
#ifdef _WIN32
    const QString base = qEnvironmentVariable("APPDATA");
#else
    const QString base = QDir::homePath() + QStringLiteral("/.config");
#endif
    return QDir::toNativeSeparators(base + QStringLiteral("/tkmm2/.data2"));
}

bool HoldsMods(const fs::path& folder) {
    std::error_code ec;
    return fs::is_directory(folder / "exefs", ec) || fs::is_directory(folder / "romfs", ec) ||
           fs::is_directory(folder / "romfslite", ec);
}

} // Anonymous namespace

ModTranslatorDialog::ModTranslatorDialog(QWidget* parent, Paths paths_, std::string title_id_,
                                         std::string build_id_, Unzip unzip_)
    : QDialog{parent}, paths{std::move(paths_)}, title_id{std::move(title_id_)},
      build_id{std::move(build_id_)}, unzip{std::move(unzip_)} {
    setWindowTitle(tr("Mod Translator"));
    resize(820, 620);

    const auto version = GameVersionName(build_id);
    auto* intro = new QLabel(
        tr("Your game version is %1. Merge your mods in TKMM first. Eden then makes its own merge "
           "in the same load order, with mods for other versions converted. TKMM's files are not "
           "changed.")
            .arg(version.empty() ? tr("unknown") : QString::fromStdString(version)));
    intro->setWordWrap(true);

    merge_line = new QLineEdit;
    library_line = new QLineEdit;
    profile_box = new QComboBox;
    const auto folder_row = [this](QLineEdit* line, const QString& title) {
        auto* row = new QHBoxLayout;
        auto* button = new QPushButton(tr("Browse..."));
        button->setAutoDefault(false);
        row->addWidget(line);
        row->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, line, title] { Browse(line, title); });
        return row;
    };
    auto* form = new QFormLayout;
    form->addRow(tr("TKMM's merged mods:"), folder_row(merge_line, tr("TKMM's merged mods")));
    form->addRow(tr("TKMM's library:"), folder_row(library_line, tr("TKMM's library")));
    form->addRow(tr("TKMM profile:"), profile_box);

    auto* add_folder = new QPushButton(tr("Add Mod Folder..."));
    auto* add_zip = new QPushButton(tr("Add Mod Zip..."));
    auto* open_folder = new QPushButton(tr("Open Mods Folder"));
    auto* add_row = new QHBoxLayout;
    add_row->addWidget(add_folder);
    add_row->addWidget(add_zip);
    add_row->addWidget(open_folder);
    add_row->addStretch();

    table = new QTableWidget(0, 3);
    table->setHorizontalHeaderLabels({tr("Mod"), tr("Status"), tr("Details")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->hide();
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(true);

    notes = new QPlainTextEdit;
    notes->setReadOnly(true);
    notes->setMaximumHeight(90);
    notes->hide();

    state_label = new QLabel;
    state_label->setWordWrap(true);

    check_button = new QPushButton(tr("Check Mods"));
    merge_button = new QPushButton(tr("Create Merge"));
    switch_button = new QPushButton;
    auto* close_button = new QPushButton(tr("Close"));
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(switch_button);
    buttons->addStretch();
    buttons->addWidget(check_button);
    buttons->addWidget(merge_button);
    buttons->addWidget(close_button);
    for (auto* button : {add_folder, add_zip, open_folder, switch_button, close_button})
        button->setAutoDefault(false);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(intro);
    layout->addLayout(form);
    layout->addLayout(add_row);
    layout->addWidget(table, 1);
    layout->addWidget(notes);
    layout->addWidget(state_label);
    layout->addLayout(buttons);

    connect(add_folder, &QPushButton::clicked, this, [this] {
        const auto folder = QFileDialog::getExistingDirectory(this, tr("Add Mod Folder"));
        if (!folder.isEmpty())
            AddMod(folder, QDir(folder).dirName());
    });
    connect(add_zip, &QPushButton::clicked, this, [this] {
        const auto file =
            QFileDialog::getOpenFileName(this, tr("Add Mod Zip"), {}, tr("Zip files (*.zip)"));
        if (file.isEmpty())
            return;
        const auto folder = unzip(file);
        if (!folder.isEmpty())
            AddMod(folder, QFileInfo(file).completeBaseName());
    });
    connect(open_folder, &QPushButton::clicked, this, [this] {
        std::error_code ec;
        fs::create_directories(ModsFolder(), ec);
        QDesktopServices::openUrl(QUrl::fromLocalFile(ToText(ModsFolder())));
    });
    connect(library_line, &QLineEdit::editingFinished, this, &ModTranslatorDialog::LoadProfiles);
    connect(check_button, &QPushButton::clicked, this, [this] { Start(true); });
    connect(merge_button, &QPushButton::clicked, this, [this] { Start(false); });
    connect(close_button, &QPushButton::clicked, this, &QDialog::accept);
    connect(switch_button, &QPushButton::clicked, this, [this] {
        const bool off = FindMerge(GameFolder(), build_id).state == MergeState::Off;
        if (!SetMergeEnabled(GameFolder(), off))
            QMessageBox::warning(this, windowTitle(), tr("The setting could not be saved."));
        UpdateState();
    });

    std::ifstream saved{paths.eden / "mod_translator" / (title_id + ".txt")};
    std::string merge;
    std::string library;
    if (std::getline(saved, merge) && std::getline(saved, library)) {
        merge_line->setText(QString::fromStdString(merge));
        library_line->setText(QString::fromStdString(library));
    } else {
        // The two places TKMM uses for Eden and other yuzu-based emulators.
        const auto sd_folder = paths.sd_card / "atmosphere" / "contents" / title_id;
        const auto load_folder = paths.load / title_id / "TKMM";
        merge_line->setText(ToText(HoldsMods(load_folder) ? load_folder : sd_folder));
        library_line->setText(DefaultLibrary());
    }
    LoadProfiles();
    UpdateState();
}

ModTranslatorDialog::~ModTranslatorDialog() = default;

void ModTranslatorDialog::reject() {
    if (!busy)
        QDialog::reject();
}

fs::path ModTranslatorDialog::GameFolder() const {
    return GetGameFolder(paths.eden, title_id);
}

fs::path ModTranslatorDialog::ModsFolder() const {
    return GetModsFolder(paths.eden, title_id);
}

void ModTranslatorDialog::Browse(QLineEdit* line, const QString& title) {
    const auto folder = QFileDialog::getExistingDirectory(this, title, line->text());
    if (folder.isEmpty())
        return;
    line->setText(QDir::toNativeSeparators(folder));
    if (line == library_line)
        LoadProfiles();
}

void ModTranslatorDialog::AddMod(const QString& folder, const QString& name) {
    const auto to = ModsFolder() / ToPath(name);
    std::error_code ec;
    if (fs::exists(to, ec)) {
        const auto answer = QMessageBox::question(
            this, windowTitle(), tr("%1 was already added. Replace it?").arg(name));
        if (answer != QMessageBox::Yes)
            return;
        fs::remove_all(to, ec);
    }
    fs::create_directories(to, ec);
    fs::copy(ToPath(folder), to, fs::copy_options::recursive, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove_all(to, ignored);
        QMessageBox::warning(this, windowTitle(),
                             tr("%1 could not be added: %2")
                                 .arg(name, QString::fromLocal8Bit(ec.message().c_str())));
        return;
    }
    const auto mod = ScanMod(to);
    if (mod.patches.empty() && mod.plugins.empty()) {
        QMessageBox::information(
            this, windowTitle(),
            tr("%1 was added. It has no code Eden can convert, so TKMM's merge of it is used as "
               "it is.")
                .arg(name));
    }
    table->setRowCount(0);
    state_label->setText(tr("%1 was added. Press Check Mods to see if it fits.").arg(name));
}

void ModTranslatorDialog::LoadProfiles() {
    const auto previous = profile_box->currentText();
    profile_box->clear();
    std::string error;
    const auto library = TkmmLibrary::Load(ToPath(library_line->text()) / "state.db", error);
    if (!library) {
        profile_box->setPlaceholderText(QString::fromStdString(error));
        return;
    }
    for (const auto& profile : library->profiles)
        profile_box->addItem(QString::fromStdString(profile.name));
    const int index = profile_box->findText(previous);
    if (index >= 0)
        profile_box->setCurrentIndex(index);
    else if (library->current_profile)
        profile_box->setCurrentIndex(static_cast<int>(*library->current_profile));
}

void ModTranslatorDialog::SaveFolders() const {
    std::error_code ec;
    fs::create_directories(paths.eden / "mod_translator", ec);
    std::ofstream file{paths.eden / "mod_translator" / (title_id + ".txt"), std::ios::trunc};
    file << merge_line->text().toStdString() << '\n' << library_line->text().toStdString() << '\n';
}

void ModTranslatorDialog::Start(bool check_only) {
    const auto merge = ToPath(merge_line->text());
    const auto library_folder = ToPath(library_line->text());
    const auto slot = FindSlot(merge, paths.sd_card, paths.load, title_id);
    if (!slot) {
        QMessageBox::warning(
            this, windowTitle(),
            tr("Eden doesn't load mods from TKMM's merged folder. In TKMM, set the merge output to "
               "%1 or %2, then merge again.")
                .arg(ToText(paths.load / title_id / "TKMM"),
                     ToText(paths.sd_card / "atmosphere" / "contents" / title_id)));
        return;
    }
    // Read the library again, since the player may have used TKMM in the meantime.
    const auto profile_name = profile_box->currentText();
    LoadProfiles();
    std::string error;
    auto library = std::make_shared<std::optional<TkmmLibrary>>(
        TkmmLibrary::Load(library_folder / "state.db", error));
    if (!*library || profile_box->currentIndex() < 0) {
        QMessageBox::warning(this, windowTitle(),
                             error.empty() ? tr("TKMM has no profile yet.")
                                           : QString::fromStdString(error));
        return;
    }
    if (!profile_name.isEmpty() && profile_name != profile_box->currentText()) {
        QMessageBox::information(this, windowTitle(),
                                 tr("The profile %1 no longer exists in TKMM. Pick one again.")
                                     .arg(profile_name));
        return;
    }
    SaveFolders();

    struct Shared {
        std::atomic<std::size_t> done{0};
        std::atomic<std::size_t> total{0};
        std::atomic<bool> cancelled{false};
        MergeResult result;
    };
    auto shared = std::make_shared<Shared>();
    const auto profile = static_cast<std::size_t>(profile_box->currentIndex());
    const auto output = GameFolder() / (slot->empty() ? fs::path{title_id}
                                                      : ToPath(QString::fromStdString(*slot)));

    auto* thread = QThread::create([=, mods = ModsFolder(), maps = GetMapsFolder(paths.eden),
                                    build = build_id] {
        const auto translator = MakeTranslator(maps, build);
        MergeRequest request;
        request.tkmm_merge = merge;
        request.tkmm_contents = library_folder / "contents";
        request.library = &**library;
        request.profile = profile;
        request.sources = ScanMods(mods);
        request.translator = &translator;
        request.output = output;
        request.check_only = check_only;
        request.progress = [shared](std::size_t done, std::size_t total) {
            shared->done = done;
            shared->total = total;
            return !shared->cancelled;
        };
        shared->result = BuildMerge(request);
    });
    thread->setParent(this);

    QProgressDialog progress{check_only ? tr("Checking mods...") : tr("Creating the merge..."),
                             tr("Cancel"), 0, 0, this};
    progress.setWindowTitle(windowTitle());
    progress.setWindowModality(Qt::WindowModal);
    progress.setAutoReset(false);
    progress.setAutoClose(false);
    progress.setMinimumDuration(0);
    if (check_only)
        progress.setCancelButton(nullptr);
    // Cancelling waits for the current file, so the window stays until the work has ended.
    connect(&progress, &QProgressDialog::canceled, this, [shared] { shared->cancelled = true; });
    QTimer timer;
    connect(&timer, &QTimer::timeout, &progress, [&] {
        if (shared->total == 0 || shared->cancelled)
            return;
        progress.setMaximum(static_cast<int>(shared->total));
        progress.setValue(static_cast<int>(shared->done));
    });
    QEventLoop loop;
    connect(thread, &QThread::finished, &loop, &QEventLoop::quit);
    // Cancelling hides the progress window at once, so this one must stay locked by itself.
    busy = true;
    setEnabled(false);
    progress.setEnabled(true);
    timer.start(100);
    thread->start();
    progress.show();
    loop.exec();
    thread->wait();
    thread->deleteLater();
    progress.close();
    setEnabled(true);
    busy = false;

    if (!shared->result.ok) {
        QMessageBox::warning(this, windowTitle(), QString::fromStdString(shared->result.error));
        UpdateState();
        return;
    }
    if (!check_only) {
        // A merge for TKMM's other output place would still be found at launch.
        std::error_code ec;
        for (fs::directory_iterator it{GameFolder(), ec}, end; !ec && it != end; it.increment(ec)) {
            std::error_code ignored;
            if (it->is_directory(ignored) && it->path() != output)
                fs::remove_all(it->path(), ignored);
        }
        SetMergeEnabled(GameFolder(), true);
    }
    Show(shared->result, check_only);
}

void ModTranslatorDialog::Show(const MergeResult& result, bool check_only) {
    table->setRowCount(0);
    for (const auto& mod : result.mods) {
        const int row = table->rowCount();
        table->insertRow(row);
        QString status;
        switch (mod.verdict) {
        case Verdict::Compatible:
            status = tr("Works as it is");
            break;
        case Verdict::Translatable:
            status = check_only ? tr("Can be converted") : tr("Converted");
            break;
        case Verdict::NeedsCheck:
            status = tr("Not sure, kept as it is");
            break;
        case Verdict::Blocked:
            status = tr("Can't be used");
            break;
        }
        QStringList reasons;
        for (const auto& reason : mod.reasons)
            reasons << QString::fromStdString(reason);
        table->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(mod.name)));
        table->setItem(row, 1, new QTableWidgetItem(status));
        table->setItem(row, 2, new QTableWidgetItem(reasons.join(QLatin1Char{'\n'})));
    }
    table->resizeRowsToContents();
    QStringList lines;
    for (const auto& note : result.notes)
        lines << QString::fromStdString(note);
    notes->setPlainText(lines.join(QLatin1Char{'\n'}));
    notes->setVisible(!lines.isEmpty());
    UpdateState();
}

void ModTranslatorDialog::UpdateState() {
    const auto state = FindMerge(GameFolder(), build_id).state;
    switch (state) {
    case MergeState::None:
        state_label->setText(tr("Eden has no merge of its own yet, so the game uses TKMM's."));
        break;
    case MergeState::Off:
        state_label->setText(tr("Eden's merge is off. The game uses TKMM's merge."));
        break;
    case MergeState::Outdated:
        state_label->setText(tr("Eden's merge is out of date, so the game uses TKMM's. Press "
                                "Create Merge to update it."));
        break;
    case MergeState::Ready:
        state_label->setText(tr("Eden's merge is on and will be used the next time you play."));
        break;
    }
    switch_button->setVisible(state != MergeState::None);
    switch_button->setText(state == MergeState::Off ? tr("Use Eden's Merge")
                                                    : tr("Use TKMM's Merge"));
}
