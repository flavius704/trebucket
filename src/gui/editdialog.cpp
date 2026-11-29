// SPDX-License-Identifier: EUPL-1.2
#include "editdialog.h"

#include "core/launchspec.h"
#include "core/library.h"
#include "core/lock.h"
#include "core/padmap.h"
#include "core/schema.h"
#include "core/util.h"
#include "core/validate.h"
#include "padleveleditor.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

namespace tb {

namespace {

QStringList lines(const QPlainTextEdit *e)
{
    QStringList out;
    for (const QString &l : e->toPlainText().split(QLatin1Char('\n')))
        if (!l.trimmed().isEmpty())
            out << l.trimmed();
    return out;
}

QStringList toStrings(const QJsonValue &v)
{
    QStringList out;
    for (const QJsonValue &x : v.toArray())
        out << x.toString();
    return out;
}

QString compactJson(const QJsonObject &o)
{
    return o.isEmpty() ? QString() : QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Indented));
}

// Keys the form owns; the rest lives in the Advanced box.
const QStringList kTopKeys{QStringLiteral("id"), QStringLiteral("label"), QStringLiteral("runner"),
                           QStringLiteral("executable"), QStringLiteral("arguments"), QStringLiteral("workingDir"),
                           QStringLiteral("env"), QStringLiteral("data"), QStringLiteral("exclude"),
                           QStringLiteral("checkpoints"), QStringLiteral("keepBuild"), QStringLiteral("gamepad"),
                           QStringLiteral("network")};
// The General and Gamepad tabs come first.
constexpr int kFirstVersionTab = 2;
const QStringList kSourceKeys{QStringLiteral("type"), QStringLiteral("path"), QStringLiteral("encoding")};
const QStringList kWineKeys{QStringLiteral("binary"), QStringLiteral("prefix"), QStringLiteral("arch"),
                            QStringLiteral("saveDirs"), QStringLiteral("dllOverrides"), QStringLiteral("debug")};

// "network" (core/gamenetwork.h) as a choice: absent, true or false.
QComboBox *networkBox(const QString &absent, const QJsonValue &v)
{
    auto *box = new QComboBox;
    box->addItem(absent, 0);
    box->addItem(QCoreApplication::translate("EditDialog", "Reaches the network"), 1);
    box->addItem(QCoreApplication::translate("EditDialog", "Cut off the network"), 2);
    box->setCurrentIndex(v.isBool() ? (v.toBool() ? 1 : 2) : 0);
    box->setToolTip(QCoreApplication::translate(
        "EditDialog", "Cut off: the game gets only loopback, no internet and no LAN, whatever the settings say. "
                      "Reaches: it gets the network even when Settings blocks games, if Settings lets games lift "
                      "that. Launching with --network=on|off goes over both."));
    return box;
}

void setNetwork(QJsonObject &o, const QComboBox *box)
{
    switch (box->currentData().toInt()) {
    case 1: o.insert(QStringLiteral("network"), true); break;
    case 2: o.insert(QStringLiteral("network"), false); break;
    default: o.remove(QStringLiteral("network"));
    }
}

QJsonObject versionTemplate(const QString &tmpl, const QString &id)
{
    QJsonObject v{{QStringLiteral("id"), id}, {QStringLiteral("runner"), tmpl},
                  {QStringLiteral("source"), QJsonObject{{QStringLiteral("type"), QStringLiteral("folder")},
                                                         {QStringLiteral("path"), QStringLiteral(".")}}}};
    if (tmpl == QLatin1String("wine")) {
        v.insert(QStringLiteral("executable"), QStringLiteral("game.exe"));
        v.insert(QStringLiteral("wine"), QJsonObject{{QStringLiteral("prefix"), QStringLiteral("game")},
                                                     {QStringLiteral("arch"), QStringLiteral("win64")}});
    } else if (tmpl == QLatin1String("dosbox-x")) {
        v.insert(QStringLiteral("executable"), QStringLiteral("dosbox-x"));
        v.insert(QStringLiteral("arguments"), QJsonArray{QStringLiteral("-fastlaunch"), QStringLiteral("-c"),
                                                         QStringLiteral("MOUNT C \"{root}\""), QStringLiteral("-c"),
                                                         QStringLiteral("C:"), QStringLiteral("-c"), QStringLiteral("GAME.EXE"),
                                                         QStringLiteral("-c"), QStringLiteral("EXIT")});
    } else if (tmpl == QLatin1String("native")) {
        v.insert(QStringLiteral("executable"), QStringLiteral("./start.sh"));
    } else {
        v.insert(QStringLiteral("executable"), QString());
    }
    return v;
}

} // namespace

// ---- one version tab ---------------------------------------------------------

class VersionEditor : public QScrollArea {
    Q_OBJECT
public:
    // isNew: a version not on disk yet (keepBuild is on unless it says otherwise).
    VersionEditor(const QString &gameFolder, const QJsonObject &v, bool isNew, QWidget *parent = nullptr);
    QJsonObject value() const;
    QString id() const { return m_id->text().trimmed(); }
    QString displayName() const { return m_label->text().trimmed().isEmpty() ? id() : m_label->text().trimmed(); }
    void setPreview(const QString &cmd, const QStringList &errors, const QString &dataNote);
    // "gamepad" of this version (edited on the Gamepad tab); undefined: not written.
    QJsonValue gamepad() const { return m_gamepad; }
    void setGamepad(const QJsonValue &v) { m_gamepad = v; }

Q_SIGNALS:
    void changed();

private:
    void updateVisibility();
    QString m_gameFolder;
    QJsonObject m_advancedValid;
    QJsonValue m_gamepad;
    QLineEdit *m_id, *m_label, *m_exe, *m_workdir, *m_source, *m_encoding, *m_data;
    QLineEdit *m_wineBinary, *m_wineDebug;
    QComboBox *m_runner, *m_sourceType, *m_winePrefix, *m_wineArch, *m_network;
    QPlainTextEdit *m_args, *m_env, *m_exclude, *m_saveDirs, *m_dllOverrides, *m_advanced;
    QCheckBox *m_checkpoints, *m_keepBuild;
    bool m_hadKeepBuild = false;  // the key was written: keep it, even when off or unused
    QGroupBox *m_wineBox, *m_archiveBox;
    QLabel *m_preview, *m_dataNote, *m_advancedError;
};

VersionEditor::VersionEditor(const QString &gameFolder, const QJsonObject &v, bool isNew, QWidget *parent)
    : QScrollArea(parent), m_gameFolder(gameFolder), m_gamepad(v.value(QLatin1String("gamepad")))
{
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    auto *w = new QWidget;
    auto *outer = new QVBoxLayout(w);

    auto *form = new QFormLayout;
    m_id = new QLineEdit(v.value(QLatin1String("id")).toString());
    m_label = new QLineEdit(v.value(QLatin1String("label")).toString());
    m_label->setPlaceholderText(tr("shown instead of the id, e.g. \"English, patched\""));
    m_runner = new QComboBox;
    m_runner->addItems({QStringLiteral("native"), QStringLiteral("wine"), QStringLiteral("dosbox-x"), QStringLiteral("custom")});
    m_runner->setCurrentText(v.value(QLatin1String("runner")).toString(QStringLiteral("native")));
    m_exe = new QLineEdit(v.value(QLatin1String("executable")).toString());
    auto *exeRow = new QHBoxLayout;
    exeRow->addWidget(m_exe);
    auto *browse = new QToolButton;
    browse->setText(QStringLiteral("…"));
    exeRow->addWidget(browse);
    connect(browse, &QToolButton::clicked, this, [this] {
        const QString f = QFileDialog::getOpenFileName(this, tr("Executable"), m_gameFolder);
        if (!f.isEmpty())
            m_exe->setText(isInside(f, m_gameFolder) ? relativeTo(f, m_gameFolder) : f);
    });
    m_args = new QPlainTextEdit(toStrings(v.value(QLatin1String("arguments"))).join(QLatin1Char('\n')));
    m_args->setPlaceholderText(tr("one argument per line; {root}, {gamedir}, {data}, {version} are expanded"));
    m_args->setMaximumHeight(90);
    m_workdir = new QLineEdit(v.value(QLatin1String("workingDir")).toString());
    m_workdir->setPlaceholderText(QStringLiteral("{root}"));
    QStringList envLines;
    const QJsonObject env = v.value(QLatin1String("env")).toObject();
    for (auto it = env.begin(); it != env.end(); ++it)
        envLines << it.key() + QLatin1Char('=') + it.value().toString();
    m_env = new QPlainTextEdit(envLines.join(QLatin1Char('\n')));
    m_env->setPlaceholderText(QStringLiteral("NAME=value, one per line"));
    m_env->setMaximumHeight(70);

    const QJsonObject src = v.value(QLatin1String("source")).toObject();
    m_sourceType = new QComboBox;
    m_sourceType->addItem(tr("Folder"), QStringLiteral("folder"));
    m_sourceType->addItem(tr("Archive (ZIP/7z)"), QStringLiteral("archive"));
    m_sourceType->addItem(tr("Layers"), QStringLiteral("layers"));
    m_sourceType->setCurrentIndex(std::max(0, m_sourceType->findData(src.value(QLatin1String("type")).toString())));
    m_source = new QLineEdit(src.value(QLatin1String("path")).toString(QStringLiteral(".")));
    m_source->setToolTip(tr("Layers: archives and folders applied in order. Edit source.layers in Advanced (JSON)."));
    auto *srcRow = new QHBoxLayout;
    srcRow->addWidget(m_sourceType);
    srcRow->addWidget(m_source, 1);
    auto *srcBrowse = new QToolButton;
    srcBrowse->setText(QStringLiteral("…"));
    srcRow->addWidget(srcBrowse);
    const auto layersMode = [this, srcBrowse] {
        const bool layers = m_sourceType->currentData().toString() == QLatin1String("layers");
        m_source->setEnabled(!layers);
        srcBrowse->setEnabled(!layers);
        if (layers)
            m_source->setText(tr("see source.layers in Advanced (JSON)"));
        else if (m_source->text() == tr("see source.layers in Advanced (JSON)"))
            m_source->setText(QStringLiteral("."));
    };
    connect(m_sourceType, &QComboBox::currentIndexChanged, this, layersMode);
    layersMode();
    connect(srcBrowse, &QToolButton::clicked, this, [this] {
        const bool archive = m_sourceType->currentData().toString() == QLatin1String("archive");
        const QString f = archive ? QFileDialog::getOpenFileName(this, tr("Archive"), m_gameFolder, tr("Archives (*.zip *.ZIP *.7z *.7Z)"))
                                  : QFileDialog::getExistingDirectory(this, tr("Game files"), m_gameFolder);
        if (!f.isEmpty()) {
            const QString rel = isInside(f, m_gameFolder) ? relativeTo(f, m_gameFolder) : f;
            m_source->setText(rel.isEmpty() ? QStringLiteral(".") : rel);
        }
    });

    form->addRow(tr("Id:"), m_id);
    form->addRow(tr("Label:"), m_label);
    form->addRow(tr("Runner:"), m_runner);
    form->addRow(tr("Executable:"), exeRow);
    form->addRow(tr("Arguments:"), m_args);
    form->addRow(tr("Working dir:"), m_workdir);
    form->addRow(tr("Environment:"), m_env);
    form->addRow(tr("Source:"), srcRow);
    m_network = networkBox(tr("As the game"), v.value(QLatin1String("network")));
    form->addRow(tr("Network:"), m_network);
    outer->addLayout(form);

    // Archive mode
    m_archiveBox = new QGroupBox(tr("Archive mode"));
    auto *af = new QFormLayout(m_archiveBox);
    m_data = new QLineEdit(v.value(QLatin1String("data")).toString());
    m_data->setPlaceholderText(defaultDataDirFor(m_id->text()));
    m_encoding = new QLineEdit(src.value(QLatin1String("encoding")).toString());
    m_encoding->setPlaceholderText(QStringLiteral("CP437"));
    m_exclude = new QPlainTextEdit(toStrings(v.value(QLatin1String("exclude"))).join(QLatin1Char('\n')));
    m_exclude->setPlaceholderText(tr("glob patterns never saved, one per line (e.g. *.log, cache/**)"));
    m_exclude->setMaximumHeight(70);
    m_checkpoints = new QCheckBox(tr("Save changes while the game runs (live checkpoints)"));
    m_checkpoints->setChecked(v.value(QLatin1String("checkpoints")).toBool(true));
    m_keepBuild = new QCheckBox(tr("Keep the build between launches"));
    m_keepBuild->setToolTip(tr("The work dir stays in the work root as <game>@<version> and is rebuilt only when a "
                               "layer or patch changes; saves still go to the data dir. Saves the time and disk "
                               "writes of extracting a big game at every launch. A folder layer can list the files "
                               "that matter in \"track\" (Advanced); otherwise all its files are compared."));
    m_hadKeepBuild = !isNew && v.contains(QLatin1String("keepBuild"));
    m_keepBuild->setChecked(v.value(QLatin1String("keepBuild")).toBool(isNew));
    m_dataNote = new QLabel;
    m_dataNote->setWordWrap(true);
    af->addRow(tr("Data dir:"), m_data);
    af->addRow(QString(), m_dataNote);
    af->addRow(tr("Name encoding:"), m_encoding);
    af->addRow(tr("Exclude:"), m_exclude);
    af->addRow(QString(), m_checkpoints);
    af->addRow(QString(), m_keepBuild);
    auto *ext = new QLabel(tr("Only files the game writes inside its own folder are saved. Files written elsewhere "
                              "(e.g. ~/.config/…, the Wine prefix) are not: map them with \"external\" in Advanced, or "
                              "use Wine save dirs."));
    ext->setWordWrap(true);
    ext->setEnabled(false);
    af->addRow(ext);
    outer->addWidget(m_archiveBox);

    // Wine
    const QJsonObject wine = v.value(QLatin1String("wine")).toObject();
    m_wineBox = new QGroupBox(tr("Wine"));
    auto *wf = new QFormLayout(m_wineBox);
    m_wineBinary = new QLineEdit(wine.value(QLatin1String("binary")).toString());
    m_wineBinary->setPlaceholderText(tr("wine from PATH; or a wine binary or Wine/Proton build folder"));
    m_winePrefix = new QComboBox;
    m_winePrefix->setEditable(true);
    m_winePrefix->addItems({QStringLiteral("game"), QStringLiteral("version")});
    m_winePrefix->setCurrentText(wine.value(QLatin1String("prefix")).toString(QStringLiteral("game")));
    m_winePrefix->setToolTip(tr("game: one prefix per game; version: one per version; or a path"));
    m_wineArch = new QComboBox;
    m_wineArch->addItems({QStringLiteral("win64"), QStringLiteral("win32")});
    m_wineArch->setCurrentText(wine.value(QLatin1String("arch")).toString(QStringLiteral("win64")));
    m_saveDirs = new QPlainTextEdit(toStrings(wine.value(QLatin1String("saveDirs"))).join(QLatin1Char('\n')));
    m_saveDirs->setPlaceholderText(tr("paths inside drive_c/users/<user>, e.g. Documents/My Games/MyGame"));
    m_saveDirs->setMaximumHeight(70);
    m_dllOverrides = new QPlainTextEdit(toStrings(wine.value(QLatin1String("dllOverrides"))).join(QLatin1Char('\n')));
    m_dllOverrides->setPlaceholderText(QStringLiteral("ddraw=n,b"));
    m_dllOverrides->setMaximumHeight(60);
    m_wineDebug = new QLineEdit(wine.value(QLatin1String("debug")).toString());
    m_wineDebug->setPlaceholderText(QStringLiteral("fixme-all"));
    wf->addRow(tr("Wine:"), m_wineBinary);
    wf->addRow(tr("Prefix:"), m_winePrefix);
    wf->addRow(tr("Arch:"), m_wineArch);
    wf->addRow(tr("Save dirs:"), m_saveDirs);
    wf->addRow(tr("DLL overrides:"), m_dllOverrides);
    wf->addRow(tr("WINEDEBUG:"), m_wineDebug);
    outer->addWidget(m_wineBox);

    // Advanced
    QJsonObject adv = v;
    for (const QString &k : kTopKeys)
        adv.remove(k);
    QJsonObject advSrc = src;
    for (const QString &k : kSourceKeys)
        advSrc.remove(k);
    adv.remove(QStringLiteral("source"));
    if (!advSrc.isEmpty())
        adv.insert(QStringLiteral("source"), advSrc);
    QJsonObject advWine = wine;
    for (const QString &k : kWineKeys)
        advWine.remove(k);
    adv.remove(QStringLiteral("wine"));
    if (!advWine.isEmpty())
        adv.insert(QStringLiteral("wine"), advWine);
    m_advancedValid = adv;
    auto *advBox = new QGroupBox(tr("Advanced (JSON)"));
    auto *avl = new QVBoxLayout(advBox);
    auto *advHelp = new QLabel(tr("Other keys of this version: pre, post, dataRules, external, workRoot, "
                                  "verifyBeforeLaunch, source.sha256/readOnly/maxSize/maxFiles, wine.drives/registry/"
                                  "waitWineserver. See `trebucket schema`."));
    advHelp->setWordWrap(true);
    advHelp->setEnabled(false);
    m_advanced = new QPlainTextEdit(compactJson(adv));
    m_advanced->setPlaceholderText(QStringLiteral("{ }"));
    QFont mono(QStringLiteral("monospace"));
    mono.setStyleHint(QFont::Monospace);
    m_advanced->setFont(mono);
    m_advanced->setMinimumHeight(90);
    m_advancedError = new QLabel;
    m_advancedError->setStyleSheet(QStringLiteral("color: palette(bright-text); background: #b03030; padding: 2px"));
    m_advancedError->hide();
    avl->addWidget(advHelp);
    avl->addWidget(m_advanced);
    avl->addWidget(m_advancedError);
    outer->addWidget(advBox);

    // Preview
    auto *pv = new QGroupBox(tr("Command"));
    auto *pvl = new QVBoxLayout(pv);
    m_preview = new QLabel;
    m_preview->setWordWrap(true);
    m_preview->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_preview->setFont(mono);
    pvl->addWidget(m_preview);
    outer->addWidget(pv);
    outer->addStretch();
    setWidget(w);

    auto emitChanged = [this] {
        updateVisibility();
        Q_EMIT changed();
    };
    for (QLineEdit *e : {m_id, m_label, m_exe, m_workdir, m_source, m_encoding, m_data, m_wineBinary, m_wineDebug})
        connect(e, &QLineEdit::textChanged, this, emitChanged);
    for (QPlainTextEdit *e : {m_args, m_env, m_exclude, m_saveDirs, m_dllOverrides})
        connect(e, &QPlainTextEdit::textChanged, this, emitChanged);
    for (QComboBox *c : {m_runner, m_sourceType, m_wineArch, m_network})
        connect(c, &QComboBox::currentIndexChanged, this, emitChanged);
    connect(m_winePrefix, &QComboBox::currentTextChanged, this, emitChanged);
    connect(m_checkpoints, &QCheckBox::toggled, this, emitChanged);
    connect(m_keepBuild, &QCheckBox::toggled, this, emitChanged);
    connect(m_id, &QLineEdit::textChanged, this, [this] { m_data->setPlaceholderText(defaultDataDirFor(id())); });
    connect(m_advanced, &QPlainTextEdit::textChanged, this, [this, emitChanged] {
        const QString t = m_advanced->toPlainText().trimmed();
        if (t.isEmpty()) {
            m_advancedValid = QJsonObject();
            m_advancedError->hide();
        } else {
            QJsonParseError pe;
            const QJsonDocument d = QJsonDocument::fromJson(t.toUtf8(), &pe);
            if (pe.error != QJsonParseError::NoError || !d.isObject()) {
                m_advancedError->setText(pe.error != QJsonParseError::NoError
                                             ? tr("Not valid JSON (%1 at %2); the last valid content is used.").arg(pe.errorString()).arg(pe.offset)
                                             : tr("Must be a JSON object; the last valid content is used."));
                m_advancedError->show();
                return;
            }
            m_advancedValid = d.object();
            m_advancedError->hide();
        }
        emitChanged();
    });
    updateVisibility();
}

void VersionEditor::updateVisibility()
{
    m_wineBox->setVisible(m_runner->currentText() == QLatin1String("wine"));
    const QString type = m_sourceType->currentData().toString();
    m_archiveBox->setVisible(type != QLatin1String("folder"));
    m_encoding->setEnabled(type == QLatin1String("archive"));
}

QJsonObject VersionEditor::value() const
{
    QJsonObject v = m_advancedValid;
    auto setStr = [](QJsonObject &o, const QString &k, const QString &s) {
        if (s.trimmed().isEmpty())
            o.remove(k);
        else
            o.insert(k, s.trimmed());
    };
    auto setList = [](QJsonObject &o, const QString &k, const QStringList &l) {
        if (l.isEmpty())
            o.remove(k);
        else
            o.insert(k, QJsonArray::fromStringList(l));
    };
    v.insert(QStringLiteral("id"), id());
    setStr(v, QStringLiteral("label"), m_label->text());
    if (m_gamepad.isUndefined() || m_gamepad.isNull())
        v.remove(QStringLiteral("gamepad"));
    else
        v.insert(QStringLiteral("gamepad"), m_gamepad);
    v.insert(QStringLiteral("runner"), m_runner->currentText());
    v.insert(QStringLiteral("executable"), m_exe->text().trimmed());
    setNetwork(v, m_network);
    // Arguments keep their exact text (no trimming inside a line).
    QStringList args;
    for (const QString &l : m_args->toPlainText().split(QLatin1Char('\n')))
        if (!l.isEmpty())
            args << l;
    setList(v, QStringLiteral("arguments"), args);
    setStr(v, QStringLiteral("workingDir"), m_workdir->text());
    QJsonObject env;
    for (const QString &l : lines(m_env)) {
        const int eq = l.indexOf(QLatin1Char('='));
        if (eq > 0)
            env.insert(l.left(eq).trimmed(), l.mid(eq + 1));
    }
    if (env.isEmpty())
        v.remove(QStringLiteral("env"));
    else
        v.insert(QStringLiteral("env"), env);

    QJsonObject src = v.value(QLatin1String("source")).toObject();
    const QString type = m_sourceType->currentData().toString();
    src.insert(QStringLiteral("type"), type);
    const bool archive = type != QLatin1String("folder");
    if (type == QLatin1String("layers")) {
        src.remove(QStringLiteral("path"));  // per layer
        src.remove(QStringLiteral("encoding"));
    } else {
        src.insert(QStringLiteral("path"), m_source->text().trimmed().isEmpty() ? QStringLiteral(".") : m_source->text().trimmed());
        if (type == QLatin1String("archive"))
            setStr(src, QStringLiteral("encoding"), m_encoding->text());
        else
            src.remove(QStringLiteral("encoding"));
    }
    v.insert(QStringLiteral("source"), src);

    if (archive) {
        setStr(v, QStringLiteral("data"), m_data->text());
        setList(v, QStringLiteral("exclude"), lines(m_exclude));
        if (m_checkpoints->isChecked())
            v.remove(QStringLiteral("checkpoints"));
        else
            v.insert(QStringLiteral("checkpoints"), false);
        if (m_keepBuild->isChecked() || m_hadKeepBuild)
            v.insert(QStringLiteral("keepBuild"), m_keepBuild->isChecked());
        else
            v.remove(QStringLiteral("keepBuild"));
    } else {
        // Archive-only keys are kept as written while the box is hidden.
        setStr(v, QStringLiteral("data"), m_data->text());
        setList(v, QStringLiteral("exclude"), lines(m_exclude));
        if (!m_checkpoints->isChecked())
            v.insert(QStringLiteral("checkpoints"), false);
        if (m_hadKeepBuild)
            v.insert(QStringLiteral("keepBuild"), m_keepBuild->isChecked());
        else
            v.remove(QStringLiteral("keepBuild"));
    }

    if (m_runner->currentText() == QLatin1String("wine") || v.contains(QLatin1String("wine"))
        || !m_wineBinary->text().isEmpty()) {
        QJsonObject w = v.value(QLatin1String("wine")).toObject();
        setStr(w, QStringLiteral("binary"), m_wineBinary->text());
        setStr(w, QStringLiteral("prefix"), m_winePrefix->currentText());
        setStr(w, QStringLiteral("arch"), m_wineArch->currentText());
        setList(w, QStringLiteral("saveDirs"), lines(m_saveDirs));
        setList(w, QStringLiteral("dllOverrides"), lines(m_dllOverrides));
        setStr(w, QStringLiteral("debug"), m_wineDebug->text());
        if (m_runner->currentText() == QLatin1String("wine") || w.size() > 2)
            v.insert(QStringLiteral("wine"), w);
        else
            v.remove(QStringLiteral("wine"));
    }
    return v;
}

void VersionEditor::setPreview(const QString &cmd, const QStringList &errors, const QString &dataNote)
{
    QString t = cmd.toHtmlEscaped();
    for (const QString &e : errors)
        t += QStringLiteral("<br><span style='color:#c03030'>%1</span>").arg(e.toHtmlEscaped());
    m_preview->setText(t);
    m_dataNote->setText(dataNote);
    m_dataNote->setVisible(!dataNote.isEmpty());
}

// ---- the dialog ------------------------------------------------------------------

EditDialog::EditDialog(const QString &folder, bool isNew, QWidget *parent)
    : QDialog(parent), m_folder(folder), m_new(isNew)
{
    {
        Library lib;
        lib.load();
        m_otherIds = lib.ids(m_folder);
    }
    auto uniqueId = [this](const QString &base) {
        const QString stem = base.isEmpty() ? QStringLiteral("game") : base;
        QString id = stem;
        for (int i = 2; m_otherIds.contains(id); ++i)
            id = stem + QLatin1Char('-') + QString::number(i);
        return id;
    };
    setWindowTitle(isNew ? tr("New game") : tr("Edit game"));
    resize(760, 720);
    auto *outer = new QVBoxLayout(this);

    m_banner = new QLabel;
    m_banner->setWordWrap(true);
    m_banner->setStyleSheet(QStringLiteral("background:#f0c040; color:black; padding:6px"));
    m_banner->hide();
    connect(m_banner, &QLabel::linkActivated, this, [this] { reloadFromDisk(); });
    outer->addWidget(m_banner);

    m_tabs = new QTabWidget;
    outer->addWidget(m_tabs, 1);

    // General tab
    auto *general = new QWidget;
    auto *gf = new QFormLayout(general);
    m_title = new QLineEdit;
    m_id = new QLineEdit;
    m_id->setToolTip(tr("Short slug, unique in the library; used by the command line (trebucket launch <id>)"));
    m_developer = new QLineEdit;
    m_publisher = new QLineEdit;
    m_year = new QSpinBox;
    m_year->setRange(1949, 2200);
    m_year->setSpecialValueText(tr("unknown"));
    m_genre = new QLineEdit;
    m_platform = new QLineEdit;
    m_platform->setPlaceholderText(tr("e.g. DOS, Windows, Linux"));
    m_status = new QLineEdit;
    m_status->setPlaceholderText(tr("e.g. playing, finished, broken"));
    m_favourite = new QCheckBox(tr("Favourite"));
    m_network = networkBox(tr("As the settings say"), QJsonValue());
    m_notes = new QPlainTextEdit;
    m_notesFormat = new QComboBox;
    m_notesFormat->addItem(tr("Markdown"), QStringLiteral("markdown"));
    m_notesFormat->addItem(tr("Plain text"), QStringLiteral("plain"));
    m_links = new QPlainTextEdit;
    m_links->setPlaceholderText(tr("one per line: Title | https://… or Title | file path, or Title | path inside archive | archive"));
    m_links->setMaximumHeight(80);
    m_custom = new QTableWidget(0, 2);
    m_custom->setHorizontalHeaderLabels({tr("Field"), tr("Value")});
    m_custom->horizontalHeader()->setStretchLastSection(true);
    m_custom->verticalHeader()->hide();
    m_custom->setMaximumHeight(130);
    auto *customRow = new QHBoxLayout;
    customRow->addWidget(m_custom, 1);
    auto *customBtns = new QVBoxLayout;
    auto *addField = new QPushButton(tr("Add"));
    auto *delField = new QPushButton(tr("Remove"));
    customBtns->addWidget(addField);
    customBtns->addWidget(delField);
    customBtns->addStretch();
    customRow->addLayout(customBtns);
    connect(addField, &QPushButton::clicked, this, [this] {
        m_custom->insertRow(m_custom->rowCount());
        m_custom->editItem(m_custom->item(m_custom->rowCount() - 1, 0));
    });
    connect(delField, &QPushButton::clicked, this, [this] {
        if (m_custom->currentRow() >= 0)
            m_custom->removeRow(m_custom->currentRow());
        scheduleRefresh();
    });
    gf->addRow(tr("Title:"), m_title);
    gf->addRow(tr("Id:"), m_id);
    gf->addRow(tr("Developer:"), m_developer);
    gf->addRow(tr("Publisher:"), m_publisher);
    gf->addRow(tr("Year:"), m_year);
    gf->addRow(tr("Genre:"), m_genre);
    gf->addRow(tr("Platform:"), m_platform);
    gf->addRow(tr("Status:"), m_status);
    gf->addRow(QString(), m_favourite);
    gf->addRow(tr("Network:"), m_network);
    auto *notesRow = new QHBoxLayout;
    notesRow->addWidget(new QLabel(tr("Format:")));
    notesRow->addWidget(m_notesFormat);
    notesRow->addStretch();
    gf->addRow(tr("Notes:"), notesRow);
    gf->addRow(m_notes);
    gf->addRow(tr("Links:"), m_links);
    gf->addRow(tr("Custom fields:"), customRow);
    m_tabs->addTab(general, tr("General"));

    // Gamepad tab
    {
        QString err;
        m_padDefaults = pad::loadDefaults(&err);
    }
    auto *padTab = new QScrollArea;
    padTab->setWidgetResizable(true);
    padTab->setFrameShape(QFrame::NoFrame);
    auto *pw = new QWidget;
    auto *pl = new QVBoxLayout(pw);
    auto *padIntro = new QLabel(tr("Turns the gamepad into keyboard and mouse while the game runs (any runner; "
                                   "needs /dev/uinput, see dist/udev/install-gamepad-rules.sh). Levels stack: the "
                                   "runner's default (Settings → Gamepad), the game's, then a version's. A game "
                                   "without a mapping gets the pad as it is."));
    padIntro->setWordWrap(true);
    padIntro->setEnabled(false);
    pl->addWidget(padIntro);
    auto *pf = new QFormLayout;
    m_padLevelBox = new QComboBox;
    m_padMode = new QComboBox;
    m_padModeNote = new QLabel;
    m_padModeNote->setWordWrap(true);
    m_padModeNote->setEnabled(false);
    pf->addRow(tr("Level:"), m_padLevelBox);
    pf->addRow(tr("Mapping:"), m_padMode);
    pf->addRow(QString(), m_padModeNote);
    pl->addLayout(pf);
    m_pad = new PadLevelEditor;
    pl->addWidget(m_pad, 1);
    m_padResultTitle = new QLabel;
    pl->addWidget(m_padResultTitle);
    m_padResult = new QPlainTextEdit;
    m_padResult->setReadOnly(true);
    {
        QFont mono(QStringLiteral("monospace"));
        mono.setStyleHint(QFont::Monospace);
        m_padResult->setFont(mono);
    }
    m_padResult->setMaximumHeight(140);
    pl->addWidget(m_padResult);
    padTab->setWidget(pw);
    m_tabs->addTab(padTab, tr("Gamepad"));
    connect(m_padLevelBox, &QComboBox::currentIndexChanged, this, [this] {
        if (m_padLoading)
            return;
        const int i = m_padLevelBox->currentData().toInt();
        m_padVersion = i > 0 && i <= m_versions.size() ? m_versions.at(i - 1) : nullptr;
        loadPadLevel();
    });
    connect(m_padMode, &QComboBox::currentIndexChanged, this, &EditDialog::padModeChanged);
    connect(m_pad, &PadLevelEditor::changed, this, &EditDialog::padEdited);

    // Version buttons
    auto *vbtns = new QHBoxLayout;
    auto *addV = new QPushButton(QIcon::fromTheme(QStringLiteral("list-add")), tr("Add version"));
    auto *addMenu = new QMenu(addV);
    addMenu->addAction(tr("Copy of the current version"), this, [this] { addVersion(QStringLiteral("copy")); });
    addMenu->addSeparator();
    addMenu->addAction(tr("Wine"), this, [this] { addVersion(QStringLiteral("wine")); });
    addMenu->addAction(tr("DOSBox-X"), this, [this] { addVersion(QStringLiteral("dosbox-x")); });
    addMenu->addAction(tr("Native"), this, [this] { addVersion(QStringLiteral("native")); });
    addMenu->addAction(tr("Custom"), this, [this] { addVersion(QStringLiteral("custom")); });
    addV->setMenu(addMenu);
    auto *delV = new QPushButton(QIcon::fromTheme(QStringLiteral("list-remove")), tr("Remove version"));
    auto *defV = new QPushButton(tr("Make default"));
    connect(delV, &QPushButton::clicked, this, &EditDialog::removeVersion);
    connect(defV, &QPushButton::clicked, this, &EditDialog::makeDefault);
    vbtns->addWidget(addV);
    vbtns->addWidget(delV);
    vbtns->addWidget(defV);
    vbtns->addStretch();
    outer->addLayout(vbtns);
    auto syncButtons = [this, delV, defV] {
        const bool onVersion = m_tabs->currentIndex() >= kFirstVersionTab;
        delV->setEnabled(onVersion && m_versions.size() > 1);
        defV->setEnabled(onVersion);
    };
    connect(m_tabs, &QTabWidget::currentChanged, this, syncButtons);

    m_issues = new QListWidget;
    m_issues->setMaximumHeight(110);
    outer->addWidget(m_issues);

    auto *bb = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    connect(bb, &QDialogButtonBox::accepted, this, &EditDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &EditDialog::reject);
    outer->addWidget(bb);

    m_refresh = new QTimer(this);
    m_refresh->setSingleShot(true);
    m_refresh->setInterval(250);
    connect(m_refresh, &QTimer::timeout, this, &EditDialog::refresh);

    for (QLineEdit *e : {m_title, m_developer, m_publisher, m_genre, m_platform, m_status})
        connect(e, &QLineEdit::textChanged, this, &EditDialog::scheduleRefresh);
    connect(m_id, &QLineEdit::textEdited, this, [this] { m_idTouched = true; });
    connect(m_id, &QLineEdit::textChanged, this, &EditDialog::scheduleRefresh);
    connect(m_title, &QLineEdit::textChanged, this, [this, uniqueId](const QString &t) {
        if (m_new && !m_idTouched)
            m_id->setText(uniqueId(slugify(t)));
    });
    connect(m_year, &QSpinBox::valueChanged, this, &EditDialog::scheduleRefresh);
    connect(m_network, &QComboBox::currentIndexChanged, this, &EditDialog::scheduleRefresh);
    connect(m_custom, &QTableWidget::itemChanged, this, &EditDialog::scheduleRefresh);

    if (isNew) {
        QJsonObject doc{{QStringLiteral("schema"), kSchemaVersion},
                        {QStringLiteral("id"), QString()},
                        {QStringLiteral("title"), QFileInfo(folder).fileName()},
                        {QStringLiteral("versions"), QJsonArray{versionTemplate(QStringLiteral("native"), QStringLiteral("main"))}}};
        load(doc);
        m_id->setText(uniqueId(slugify(m_title->text())));
    } else {
        QFile f(folder + QLatin1Char('/') + QLatin1String(kGameFile));
        if (f.open(QIODevice::ReadOnly))
            m_diskContent = f.readAll();
        load(QJsonDocument::fromJson(m_diskContent).object());
    }
    syncButtons();
    refresh();
}

void EditDialog::load(const QJsonObject &doc)
{
    m_original = doc;
    m_title->setText(doc.value(QLatin1String("title")).toString());
    m_id->setText(doc.value(QLatin1String("id")).toString());
    m_developer->setText(doc.value(QLatin1String("developer")).toString());
    m_publisher->setText(doc.value(QLatin1String("publisher")).toString());
    m_year->setValue(doc.value(QLatin1String("year")).isDouble() ? doc.value(QLatin1String("year")).toInt() : m_year->minimum());
    m_genre->setText(doc.value(QLatin1String("genre")).toString());
    m_platform->setText(doc.value(QLatin1String("platform")).toString());
    m_status->setText(doc.value(QLatin1String("status")).toString());
    m_favourite->setChecked(doc.value(QLatin1String("favourite")).toBool());
    {
        const QJsonValue n = doc.value(QLatin1String("network"));
        m_network->setCurrentIndex(n.isBool() ? (n.toBool() ? 1 : 2) : 0);
    }
    m_notes->setPlainText(doc.value(QLatin1String("notes")).toString());
    m_notesFormat->setCurrentIndex(doc.value(QLatin1String("notesFormat")).toString() == QLatin1String("plain") ? 1 : 0);
    QStringList links;
    for (const QJsonValue &l : doc.value(QLatin1String("links")).toArray()) {
        const QJsonObject o = l.toObject();
        const QString t = o.value(QLatin1String("title")).toString();
        const QString url = o.value(QLatin1String("url")).toString();
        const QString archive = o.value(QLatin1String("archive")).toString();
        if (!archive.isEmpty())
            links << t + QStringLiteral(" | ") + url + QStringLiteral(" | ") + archive;
        else
            links << (t.isEmpty() ? url : t + QStringLiteral(" | ") + url);
    }
    m_links->setPlainText(links.join(QLatin1Char('\n')));
    m_custom->setRowCount(0);
    const QJsonObject custom = doc.value(QLatin1String("custom")).toObject();
    for (auto it = custom.begin(); it != custom.end(); ++it) {
        const int r = m_custom->rowCount();
        m_custom->insertRow(r);
        m_custom->setItem(r, 0, new QTableWidgetItem(it.key()));
        const QJsonValue v = it.value();
        m_custom->setItem(r, 1, new QTableWidgetItem(v.isString() ? v.toString()
                                                                  : QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)));
    }
    m_defaultVersion = doc.value(QLatin1String("defaultVersion")).toString();
    m_padGame = doc.value(QLatin1String("gamepad"));
    m_padVersion = nullptr;
    m_padStash.clear();

    while (m_tabs->count() > kFirstVersionTab) {
        QWidget *w = m_tabs->widget(kFirstVersionTab);
        m_tabs->removeTab(kFirstVersionTab);
        w->deleteLater();
    }
    m_versions.clear();
    for (const QJsonValue &v : doc.value(QLatin1String("versions")).toArray()) {
        auto *ed = new VersionEditor(m_folder, v.toObject(), m_new);
        connect(ed, &VersionEditor::changed, this, &EditDialog::scheduleRefresh);
        m_versions << ed;
        m_tabs->addTab(ed, ed->displayName());
    }
    updateTabTitles();
    loadPadLevel();
}

QJsonObject EditDialog::collect() const
{
    QJsonObject doc = m_original;
    doc.insert(QStringLiteral("schema"), doc.value(QLatin1String("schema")).toInt(kSchemaVersion));
    doc.insert(QStringLiteral("id"), m_id->text().trimmed());
    doc.insert(QStringLiteral("title"), m_title->text().trimmed());
    auto setStr = [&doc](const char *k, const QString &s) {
        if (s.trimmed().isEmpty())
            doc.remove(QLatin1String(k));
        else
            doc.insert(QLatin1String(k), s.trimmed());
    };
    setStr("developer", m_developer->text());
    setStr("publisher", m_publisher->text());
    setStr("genre", m_genre->text());
    setStr("platform", m_platform->text());
    setStr("status", m_status->text());
    if (m_year->value() == m_year->minimum())
        doc.remove(QStringLiteral("year"));
    else
        doc.insert(QStringLiteral("year"), m_year->value());
    if (m_favourite->isChecked())
        doc.insert(QStringLiteral("favourite"), true);
    else
        doc.remove(QStringLiteral("favourite"));
    setNetwork(doc, m_network);
    if (m_notes->toPlainText().trimmed().isEmpty())
        doc.remove(QStringLiteral("notes"));
    else
        doc.insert(QStringLiteral("notes"), m_notes->toPlainText());
    if (m_notesFormat->currentIndex() == 1)
        doc.insert(QStringLiteral("notesFormat"), QStringLiteral("plain"));
    else
        doc.remove(QStringLiteral("notesFormat"));
    // "url", "title | url" or "title | url | archive"; other keys (encoding)
    // are kept from the link with the same url and archive.
    const QJsonArray oldLinks = m_original.value(QLatin1String("links")).toArray();
    QJsonArray links;
    for (const QString &l : lines(m_links)) {
        QStringList parts = l.split(QLatin1Char('|'));
        for (QString &p : parts)
            p = p.trimmed();
        QString title, url, archive;
        if (parts.size() == 1) {
            url = parts[0];
        } else if (parts.size() == 2) {
            title = parts[0];
            url = parts[1];
        } else {
            title = parts.takeFirst();
            archive = parts.takeLast();
            url = parts.join(QLatin1Char('|'));
        }
        QJsonObject o;
        for (const QJsonValue &x : oldLinks) {
            const QJsonObject old = x.toObject();
            if (old.value(QLatin1String("url")).toString() == url
                && old.value(QLatin1String("archive")).toString() == archive) {
                o = old;
                break;
            }
        }
        o.remove(QStringLiteral("title"));
        o.remove(QStringLiteral("archive"));
        if (!title.isEmpty())
            o.insert(QStringLiteral("title"), title);
        o.insert(QStringLiteral("url"), url);
        if (!archive.isEmpty())
            o.insert(QStringLiteral("archive"), archive);
        links.append(o);
    }
    if (links.isEmpty())
        doc.remove(QStringLiteral("links"));
    else
        doc.insert(QStringLiteral("links"), links);
    QJsonObject custom;
    for (int r = 0; r < m_custom->rowCount(); ++r) {
        const QString k = m_custom->item(r, 0) ? m_custom->item(r, 0)->text().trimmed() : QString();
        const QString v = m_custom->item(r, 1) ? m_custom->item(r, 1)->text() : QString();
        if (k.isEmpty())
            continue;
        // Numbers and booleans stay typed; everything else is a string.
        const QJsonDocument d = QJsonDocument::fromJson(QStringLiteral("[%1]").arg(v).toUtf8());
        const QJsonValue parsed = d.isArray() && d.array().size() == 1 ? d.array().at(0) : QJsonValue();
        custom.insert(k, (parsed.isDouble() || parsed.isBool()) ? parsed : QJsonValue(v));
    }
    if (custom.isEmpty())
        doc.remove(QStringLiteral("custom"));
    else
        doc.insert(QStringLiteral("custom"), custom);
    if (m_padGame.isObject())
        doc.insert(QStringLiteral("gamepad"), m_padGame);
    else
        doc.remove(QStringLiteral("gamepad"));
    QJsonArray vs;
    for (const VersionEditor *e : m_versions)
        vs.append(e->value());
    doc.insert(QStringLiteral("versions"), vs);
    if (m_defaultVersion.isEmpty())
        doc.remove(QStringLiteral("defaultVersion"));
    else
        doc.insert(QStringLiteral("defaultVersion"), m_defaultVersion);
    return doc;
}

void EditDialog::scheduleRefresh() { m_refresh->start(); }

void EditDialog::updateTabTitles()
{
    for (int i = 0; i < m_versions.size(); ++i) {
        const VersionEditor *e = m_versions.at(i);
        const bool isDefault = m_defaultVersion.isEmpty() ? i == 0 : e->id() == m_defaultVersion;
        m_tabs->setTabText(i + kFirstVersionTab, e->displayName() + (isDefault && m_versions.size() > 1 ? QStringLiteral(" ★") : QString()));
    }
}

void EditDialog::refresh()
{
    updateTabTitles();
    updatePadLevels();
    updatePadResult();
    const QJsonObject doc = collect();
    Game g;
    g.folder = m_folder;
    g.doc = doc;
    for (int i = 0; i < m_versions.size(); ++i) {
        const Version v = Version::fromJson(m_versions.at(i)->value());
        const QString root = v.isArchive() ? QStringLiteral("{root}") : g.sourcePath(v);
        const LaunchSpec s = buildLaunchSpec(g, v, root);
        QStringList q;
        for (const QString &a : s.argv)
            q << (a.contains(QLatin1Char(' ')) || a.isEmpty() ? QLatin1Char('"') + a + QLatin1Char('"') : a);
        QString cmd = tr("in %1:\n%2").arg(s.workingDir, q.join(QLatin1Char(' ')));
        QString note;
        if (v.isArchive()) {
            QStringList parts;
            for (const QString &d : g.dataDirs(v)) {
                const QStringList others = g.versionsUsingDataDir(d, v.id);
                if (!others.isEmpty())
                    parts << tr("%1 is shared with %2: their saves mix.").arg(relativeTo(d, m_folder), others.join(QLatin1String(", ")));
            }
            note = parts.join(QLatin1Char('\n'));
        }
        m_versions.at(i)->setPreview(cmd, s.errors, note);
    }
    m_issues->clear();
    ValidateOptions vo;
    vo.otherIds = m_otherIds;
    const Issues issues = validateDocument(doc, m_folder, vo);
    for (const Issue &i : issues) {
        auto *it = new QListWidgetItem(QIcon::fromTheme(i.level == Issue::Error ? QStringLiteral("dialog-error") : QStringLiteral("dialog-warning")),
                                       (i.path.isEmpty() ? QString() : i.path + QStringLiteral(": ")) + i.message);
        m_issues->addItem(it);
    }
    if (issues.isEmpty())
        m_issues->addItem(new QListWidgetItem(QIcon::fromTheme(QStringLiteral("dialog-ok")), tr("No problems found.")));
}

void EditDialog::addVersion(const QString &tmpl)
{
    QStringList ids;
    for (const VersionEditor *e : m_versions)
        ids << e->id();
    QString id = QStringLiteral("v%1").arg(m_versions.size() + 1);
    for (int i = 2; ids.contains(id); ++i)
        id = QStringLiteral("v%1").arg(m_versions.size() + i);
    QJsonObject v;
    if (tmpl == QLatin1String("copy")) {
        const int cur = qBound(0, m_tabs->currentIndex() - kFirstVersionTab, int(m_versions.size()) - 1);
        v = m_versions.isEmpty() ? versionTemplate(QStringLiteral("native"), id) : m_versions.at(cur)->value();
        v.insert(QStringLiteral("id"), id);
        v.remove(QStringLiteral("label"));
        v.remove(QStringLiteral("data"));
        // A copy is a new build: kept unless the original says no.
        if (v.value(QLatin1String("keepBuild")) != QJsonValue(false))
            v.remove(QStringLiteral("keepBuild"));
    } else {
        v = versionTemplate(tmpl, id);
    }
    auto *ed = new VersionEditor(m_folder, v, true);
    connect(ed, &VersionEditor::changed, this, &EditDialog::scheduleRefresh);
    m_versions << ed;
    m_tabs->addTab(ed, ed->displayName());
    m_tabs->setCurrentWidget(ed);
    scheduleRefresh();
}

void EditDialog::removeVersion()
{
    const int i = m_tabs->currentIndex() - kFirstVersionTab;
    if (i < 0 || i >= m_versions.size() || m_versions.size() < 2)
        return;
    VersionEditor *e = m_versions.at(i);
    if (QMessageBox::question(this, tr("Remove version"),
                              tr("Remove version \"%1\"? Its data dir and logs stay on disk.").arg(e->displayName()))
        != QMessageBox::Yes)
        return;
    if (m_defaultVersion == e->id())
        m_defaultVersion.clear();
    m_versions.removeAt(i);
    m_tabs->removeTab(i + kFirstVersionTab);
    e->deleteLater();
    m_padStash.remove(e);
    if (m_padVersion == e) {
        m_padVersion = nullptr;
        loadPadLevel();
    }
    updatePadLevels();
    scheduleRefresh();
}

void EditDialog::makeDefault()
{
    const int i = m_tabs->currentIndex() - kFirstVersionTab;
    if (i < 0 || i >= m_versions.size())
        return;
    m_defaultVersion = i == 0 ? QString() : m_versions.at(i)->id();
    scheduleRefresh();
}

// ---- the Gamepad tab -------------------------------------------------------------

void EditDialog::updatePadLevels()
{
    m_padLoading = true;
    m_padLevelBox->clear();
    m_padLevelBox->addItem(tr("The game (all its versions)"), 0);
    int current = 0;
    for (int i = 0; i < m_versions.size(); ++i) {
        m_padLevelBox->addItem(tr("Version %1").arg(m_versions.at(i)->displayName()), i + 1);
        if (m_versions.at(i) == m_padVersion)
            current = i + 1;
    }
    m_padLevelBox->setCurrentIndex(current);
    m_padLoading = false;
}

QJsonValue EditDialog::padLevel() const { return m_padVersion ? m_padVersion->gamepad() : m_padGame; }

void EditDialog::setPadLevel(const QJsonValue &v)
{
    if (m_padVersion)
        m_padVersion->setGamepad(v);
    else
        m_padGame = v;
}

void EditDialog::loadPadLevel()
{
    m_padLoading = true;
    const QJsonValue v = padLevel();
    m_padMode->clear();
    if (m_padVersion) {
        m_padMode->addItem(tr("Same as the game"), QStringLiteral("inherit"));
        m_padMode->addItem(tr("Off for this version"), QStringLiteral("off"));
        m_padMode->addItem(tr("Own changes on top of the game's"), QStringLiteral("own"));
        m_padMode->setCurrentIndex(v.isObject() ? 2 : (v.isBool() && !v.toBool()) ? 1 : 0);
    } else {
        m_padMode->addItem(tr("Not mapped: the game gets the pad as it is"), QStringLiteral("off"));
        m_padMode->addItem(tr("Mapped"), QStringLiteral("own"));
        m_padMode->setCurrentIndex(v.isObject() ? 1 : 0);
    }
    m_pad->setValue(v.toObject());
    m_pad->setEnabled(v.isObject());
    m_padLoading = false;
    updatePadResult();
}

void EditDialog::padModeChanged()
{
    if (m_padLoading)
        return;
    const QString mode = m_padMode->currentData().toString();
    const void *key = m_padVersion ? static_cast<const void *>(m_padVersion) : static_cast<const void *>(this);
    const QJsonValue old = padLevel();
    if (old.isObject())
        m_padStash.insert(key, old.toObject());
    if (mode == QLatin1String("own"))
        setPadLevel(m_padStash.value(key));
    else if (mode == QLatin1String("off") && m_padVersion)
        setPadLevel(false);
    else
        setPadLevel(QJsonValue(QJsonValue::Undefined));
    m_pad->setValue(padLevel().toObject());
    m_pad->setEnabled(mode == QLatin1String("own"));
    scheduleRefresh();
}

void EditDialog::padEdited()
{
    if (m_padLoading || !padLevel().isObject())
        return;
    setPadLevel(m_pad->value());
    scheduleRefresh();
}

void EditDialog::updatePadResult()
{
    // The version picked, else the default one.
    const VersionEditor *ed = m_padVersion;
    if (!ed && !m_versions.isEmpty()) {
        ed = m_versions.first();
        for (const VersionEditor *e : m_versions)
            if (e->id() == m_defaultVersion)
                ed = e;
    }
    QStringList layers;
    const auto addLayers = [&layers](const QJsonValue &level) {
        for (const QString &l : level.toObject().value(QLatin1String("layers")).toObject().keys())
            if (!layers.contains(l))
                layers << l;
    };
    addLayers(m_padGame);
    if (!ed) {
        m_pad->setOtherLayers(layers);
        m_padResultTitle->clear();
        m_padResult->clear();
        return;
    }
    const Version v = Version::fromJson(ed->value());
    bool fromLibs = false;
    const QJsonObject runnerDef = pad::versionDefault(m_padDefaults, v, &fromLibs);
    addLayers(runnerDef);
    addLayers(ed->gamepad());
    m_pad->setOtherLayers(layers);
    const auto merged = pad::resolve(runnerDef, pad::Levels{m_padGame, ed->gamepad()}, fromLibs);
    m_padModeNote->setText(m_padVersion ? QString()
                           : fromLibs   ? tr("On top of the default of the shared libraries this version takes.")
                           : runnerDef.isEmpty()
                               ? tr("No default for the runner %1 yet.").arg(pad::runnerKey(v))
                               : tr("On top of the %1 default from Settings → Gamepad.").arg(pad::runnerKey(v)));
    m_padModeNote->setVisible(!m_padModeNote->text().isEmpty());
    m_padResultTitle->setText(tr("What version %1 ends up with:").arg(ed->displayName()));
    m_padResult->setPlainText(merged ? mappingSummary(*merged) : tr("Not mapped: the game gets the pad as it is."));
}

void EditDialog::fileChangedOnDisk()
{
    if (m_new)
        return;
    QFile f(m_folder + QLatin1Char('/') + QLatin1String(kGameFile));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QByteArray now = f.readAll();
    if (now == m_diskContent) {
        m_banner->hide();
        return;
    }
    m_banner->setText(tr("trebucket.json was changed on disk (by the CLI or another program) after this dialog opened. "
                         "Saving will overwrite those changes. <a href='reload'>Reload from disk</a> (discards your edits here)."));
    m_banner->show();
}

void EditDialog::reloadFromDisk()
{
    QFile f(m_folder + QLatin1Char('/') + QLatin1String(kGameFile));
    if (!f.open(QIODevice::ReadOnly))
        return;
    m_diskContent = f.readAll();
    load(QJsonDocument::fromJson(m_diskContent).object());
    m_banner->hide();
    refresh();
}

void EditDialog::accept()
{
    const QJsonObject doc = collect();
    Library lib;
    lib.load();
    ValidateOptions vo;
    vo.otherIds = lib.ids(m_folder);
    vo.checkFiles = false;
    const Issues issues = validateDocument(doc, m_folder, vo);
    if (hasErrors(issues)) {
        QStringList msgs;
        for (const Issue &i : issues)
            if (i.level == Issue::Error)
                msgs << (i.path.isEmpty() ? i.message : i.path + QStringLiteral(": ") + i.message);
        if (QMessageBox::warning(this, tr("Invalid"), tr("trebucket.json would be invalid:\n\n%1\n\nSave anyway?").arg(msgs.mid(0, 10).join(QLatin1Char('\n'))),
                                 QMessageBox::Save | QMessageBox::Cancel, QMessageBox::Cancel)
            != QMessageBox::Save)
            return;
    }
    const QString file = m_folder + QLatin1Char('/') + QLatin1String(kGameFile);
    QString err;
    {
        auto lk = lockForWrite(file, &err);
        if (!lk) {
            QMessageBox::critical(this, tr("Save"), err);
            return;
        }
        QFile f(file);
        QByteArray now;
        if (f.open(QIODevice::ReadOnly))
            now = f.readAll();
        if (m_new && f.exists()) {
            QMessageBox::critical(this, tr("Save"), tr("%1 was created meanwhile; use Add game instead.").arg(file));
            return;
        }
        if (!m_new && now != m_diskContent
            && QMessageBox::warning(this, tr("Save"), tr("trebucket.json was changed on disk. Overwrite those changes?"),
                                    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel)
                   != QMessageBox::Yes)
            return;
        const QByteArray data = QJsonDocument(doc).toJson(QJsonDocument::Indented);
        if (!atomicWrite(file, data, &err)) {
            QMessageBox::critical(this, tr("Save"), err);
            return;
        }
        m_diskContent = data;
    }
    if (m_new) {
        const QString folder = canonicalFolder(m_folder);
        if (!Library::modify([&](QStringList &fs) {
                for (const QString &f : fs)
                    if (canonicalFolder(f) == folder)
                        return false;
                fs << folder;
                return true;
            }, &err) && !err.isEmpty()) {
            QMessageBox::critical(this, tr("Save"), err);
            return;
        }
    }
    QDialog::accept();
}

} // namespace tb

#include "editdialog.moc"
