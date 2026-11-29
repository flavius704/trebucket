// SPDX-License-Identifier: EUPL-1.2
#include "padleveleditor.h"

#include "core/padmap.h"
#ifdef TREBUCKET_HAVE_SDL
#include "pad/sdlreader.h"
#endif

#include <optional>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QGuiApplication>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSet>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

namespace tb {

namespace {

enum Col { ColButton, ColAction, ColRecord, ColTurbo, ColToggle };

const char *const kStickKeys[2] = {"leftStick", "rightStick"};
const char *const kDirKeys[4] = {"up", "down", "left", "right"};

QString linuxKeyFor(const QKeyEvent *e)
{
    // X11 and Wayland both report the XKB keycode: the evdev code + 8.
    const quint32 sc = e->nativeScanCode();
    if (sc > 8) {
        const QString n = pad::keyName(int(sc - 8));
        if (!n.startsWith(QLatin1Char('#')))
            return n;
    }
    switch (e->key()) {
    case Qt::Key_Control: return QStringLiteral("ctrl");
    case Qt::Key_Shift: return QStringLiteral("shift");
    case Qt::Key_Alt: return QStringLiteral("alt");
    case Qt::Key_Meta: return QStringLiteral("meta");
    case Qt::Key_Escape: return QStringLiteral("esc");
    case Qt::Key_Return: return QStringLiteral("enter");
    case Qt::Key_Space: return QStringLiteral("space");
    case Qt::Key_Tab: return QStringLiteral("tab");
    default: break;
    }
    const QString t = QKeySequence(e->key()).toString().toLower();
    return pad::keyNames().contains(t) ? t : QString();
}

QString mouseName(Qt::MouseButton b)
{
    switch (b) {
    case Qt::LeftButton: return QStringLiteral("mouse_left");
    case Qt::RightButton: return QStringLiteral("mouse_right");
    case Qt::MiddleButton: return QStringLiteral("mouse_middle");
    case Qt::BackButton: return QStringLiteral("mouse_back");
    case Qt::ForwardButton: return QStringLiteral("mouse_forward");
    default: return QString();
    }
}

// Takes every key while it has focus (Tab, Esc and Enter too): the keys
// held together make the combination, done when the last one goes up.
// Mouse buttons and the wheel count when used over it.
class KeyCatcher : public QFrame {
public:
    std::function<void(const QString &)> done;
    std::function<void(const QString &)> progress;

    KeyCatcher()
    {
        setFocusPolicy(Qt::StrongFocus);
        setFrameShape(QFrame::StyledPanel);
        setMinimumSize(320, 110);
    }

protected:
    bool event(QEvent *e) override
    {
        if (e->type() == QEvent::KeyPress || e->type() == QEvent::ShortcutOverride) {
            auto *k = static_cast<QKeyEvent *>(e);
            e->accept();
            if (e->type() == QEvent::KeyPress && !k->isAutoRepeat()) {
                const QString n = linuxKeyFor(k);
                m_down.insert(k->nativeScanCode() ? int(k->nativeScanCode()) : k->key());
                if (!n.isEmpty() && !m_names.contains(n))
                    m_names << n;
                if (progress)
                    progress(m_names.join(QLatin1Char('+')));
            }
            return true;
        }
        if (e->type() == QEvent::KeyRelease) {
            auto *k = static_cast<QKeyEvent *>(e);
            if (!k->isAutoRepeat()) {
                m_down.remove(k->nativeScanCode() ? int(k->nativeScanCode()) : k->key());
                if (m_down.isEmpty() && !m_names.isEmpty())
                    finish(m_names.join(QLatin1Char('+')));
            }
            return true;
        }
        return QFrame::event(e);
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        const QString n = mouseName(e->button());
        if (n.isEmpty())
            return;
        // Held keys make a modifier combination: ctrl+mouse_left.
        QStringList parts = m_names;
        parts << n;
        finish(parts.join(QLatin1Char('+')));
    }
    void wheelEvent(QWheelEvent *e) override
    {
        const QPoint d = e->angleDelta();
        QString n;
        if (qAbs(d.y()) >= qAbs(d.x()) && d.y())
            n = d.y() > 0 ? QStringLiteral("wheel_up") : QStringLiteral("wheel_down");
        else if (d.x())
            n = d.x() > 0 ? QStringLiteral("wheel_left") : QStringLiteral("wheel_right");
        if (!n.isEmpty())
            finish(n);
    }
    void focusOutEvent(QFocusEvent *e) override
    {
        m_down.clear();
        QFrame::focusOutEvent(e);
    }

private:
    void finish(const QString &combo)
    {
        if (m_finished)
            return;
        m_finished = true;
        if (done)
            done(combo);
    }
    QSet<int> m_down;
    QStringList m_names;
    bool m_finished = false;
};

// Speed, dead zone and threshold: the lowest value reads "default" and
// leaves the field out.
QDoubleSpinBox *defaultSpin(double min, double max, double step, int decimals, const QString &suffix = QString())
{
    auto *s = new QDoubleSpinBox;
    s->setRange(min - step, max);
    s->setSingleStep(step);
    s->setDecimals(decimals);
    s->setSuffix(suffix);
    s->setSpecialValueText(QObject::tr("default"));
    s->setValue(s->minimum());
    return s;
}

bool isDefault(const QDoubleSpinBox *s) { return s->value() <= s->minimum(); }

QString actionKeyText(const QJsonValue &v)
{
    if (v.isString())
        return v.toString();
    const QJsonObject o = v.toObject();
    if (o.contains(QLatin1String("layer")))
        return QStringLiteral("layer ") + o.value(QLatin1String("layer")).toString();
    if (o.contains(QLatin1String("disc"))) {
        const QJsonValue d = o.value(QLatin1String("disc"));
        QString s = QStringLiteral("disc ") + (d.isDouble() ? QString::number(d.toInt()) : d.toString());
        if (o.contains(QLatin1String("drive")))
            s += QLatin1Char(' ') + o.value(QLatin1String("drive")).toString();
        return s;
    }
    return o.value(QLatin1String("key")).toString();
}

// "disc next", "disc 2 e:" as the mapping's object; nullopt when it is no
// disc action (or a malformed one, which stays red).
std::optional<QJsonObject> discAction(const QString &text)
{
    const QStringList w = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (w.value(0) != QLatin1String("disc") || w.size() < 2 || w.size() > 3)
        return std::nullopt;
    const QString t = w.at(1).toLower();
    bool isNumber = false;
    const int n = t.toInt(&isNumber);
    if (!(isNumber && n >= 1) && t != QLatin1String("next") && t != QLatin1String("previous") && t != QLatin1String("eject"))
        return std::nullopt;
    QJsonObject o{{QStringLiteral("disc"), isNumber ? QJsonValue(n) : QJsonValue(t)}};
    if (w.size() == 3) {
        QString l = w.at(2).toLower();
        if (l.endsWith(QLatin1Char(':')))
            l.chop(1);
        if (l.size() != 1 || l.at(0) < QLatin1Char('a') || l.at(0) > QLatin1Char('z'))
            return std::nullopt;
        o.insert(QStringLiteral("drive"), l);
    }
    return o;
}

} // namespace

QString mappingSummary(const QJsonObject &merged)
{
    const pad::Mapping m = pad::parse(merged);
    QStringList out;
    const auto layerLines = [&out](const QString &name, const pad::Layer &l) {
        for (int b = 0; b < pad::Guide; ++b) {
            const auto it = l.buttons.constFind(b);
            if (it != l.buttons.constEnd())
                out << QStringLiteral("%1  %2  %3").arg(name, pad::buttonName(pad::Button(b)).leftJustified(8), pad::actionText(*it));
        }
        if (l.left)
            out << QStringLiteral("%1  %2  %3").arg(name, QStringLiteral("l-stick "), pad::stickText(*l.left));
        if (l.right)
            out << QStringLiteral("%1  %2  %3").arg(name, QStringLiteral("r-stick "), pad::stickText(*l.right));
    };
    int width = 4;
    for (auto it = m.layers.constBegin(); it != m.layers.constEnd(); ++it)
        width = qMax(width, int(it.key().size()));
    layerLines(QStringLiteral("base").leftJustified(width), m.base);
    for (auto it = m.layers.constBegin(); it != m.layers.constEnd(); ++it)
        layerLines(it.key().leftJustified(width), *it);
    if (out.isEmpty())
        out << QObject::tr("(nothing mapped yet)");
    out.prepend(m.passthrough ? QObject::tr("The game sees the real pad too.") : QObject::tr("The real pad is hidden from the game."));
    return out.join(QLatin1Char('\n'));
}

QString recordKeyCombo(QWidget *parent, const QString &what)
{
    QDialog d(parent);
    d.setWindowTitle(QObject::tr("Record a key"));
    auto *l = new QVBoxLayout(&d);
    auto *hint = new QLabel(QObject::tr("%1: press a key or a combination (held together), or click or scroll "
                                        "the mouse in the box.").arg(what));
    hint->setWordWrap(true);
    l->addWidget(hint);
    auto *catcher = new KeyCatcher;
    auto *cl = new QVBoxLayout(catcher);
    auto *shown = new QLabel(QObject::tr("waiting…"));
    shown->setAlignment(Qt::AlignCenter);
    QFont f = shown->font();
    f.setPointSizeF(f.pointSizeF() * 1.6);
    shown->setFont(f);
    cl->addWidget(shown);
    l->addWidget(catcher, 1);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Cancel);
    for (QAbstractButton *b : bb->buttons())
        b->setFocusPolicy(Qt::NoFocus);
    QObject::connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    l->addWidget(bb);
    QString result;
    catcher->progress = [shown](const QString &s) { shown->setText(s); };
    catcher->done = [&](const QString &s) {
        result = s;
        shown->setText(s);
        QTimer::singleShot(250, &d, &QDialog::accept);
    };
    catcher->setFocus();
    return d.exec() == QDialog::Accepted ? result : QString();
}

PadLevelEditor::PadLevelEditor(QWidget *parent) : QWidget(parent)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *top = new QFormLayout;
    m_passthrough = new QComboBox;
    m_passthrough->addItem(tr("(not set: hidden unless a lower level says otherwise)"));
    m_passthrough->addItem(tr("Hidden from the game"), false);
    m_passthrough->addItem(tr("The game sees it too"), true);
    m_passthrough->setToolTip(tr("Hidden: the game sees only the keys and mouse, not the pad (the pad's input "
                                 "nodes are grabbed and SDL and Wine are told to leave it alone)."));
    top->addRow(tr("Real pad:"), m_passthrough);
    auto *layerRow = new QHBoxLayout;
    m_layer = new QComboBox;
    m_layer->setToolTip(tr("A layer is put on top while a button whose action is \"layer <name>\" is held."));
    m_addLayer = new QPushButton(QIcon::fromTheme(QStringLiteral("list-add")), tr("Add layer…"));
    m_removeLayer = new QPushButton(QIcon::fromTheme(QStringLiteral("list-remove")), tr("Remove layer"));
    layerRow->addWidget(m_layer, 1);
    layerRow->addWidget(m_addLayer);
    layerRow->addWidget(m_removeLayer);
    top->addRow(tr("Editing:"), layerRow);
    m_dpad = new QComboBox;
    m_dpad->addItem(tr("(not set)"));
    m_dpad->addItem(tr("arrow keys"), QStringLiteral("arrows"));
    m_dpad->addItem(tr("W A S D"), QStringLiteral("wasd"));
    m_dpad->addItem(tr("nothing"), QStringLiteral("none"));
    m_dpad->setToolTip(tr("The four d-pad buttons at once; a d-pad button set in the table still wins."));
    top->addRow(tr("D-pad:"), m_dpad);
    outer->addLayout(top);

    m_padNote = new QLabel;
    m_padNote->setWordWrap(true);
    m_padNote->setEnabled(false);
    outer->addWidget(m_padNote);

    const QStringList names = pad::mappableButtonNames();
    m_buttons = new QTableWidget(int(names.size()), 5);
    m_buttons->setHorizontalHeaderLabels({tr("Button"), tr("Action"), QString(), tr("Turbo"), tr("Toggle")});
    m_buttons->verticalHeader()->hide();
    m_buttons->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_buttons->setSelectionMode(QAbstractItemView::SingleSelection);
    m_buttons->horizontalHeader()->setSectionResizeMode(ColAction, QHeaderView::Stretch);
    m_buttons->horizontalHeader()->setSectionResizeMode(ColButton, QHeaderView::ResizeToContents);
    for (int r = 0; r < names.size(); ++r) {
        auto *it = new QTableWidgetItem(names.at(r));
        it->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        m_buttons->setItem(r, ColButton, it);
        auto *action = new QComboBox;
        action->setEditable(true);
        action->setInsertPolicy(QComboBox::NoInsert);
        action->lineEdit()->setPlaceholderText(tr("not set"));
        action->setToolTip(tr("A key or combination (ctrl+s), mouse_left…, wheel_up…, none, \"layer <name>\", or "
                              "\"disc next|previous|eject|N [drive:]\" to change the disc. "
                              "`trebucket pad keys` lists the names."));
        m_buttons->setCellWidget(r, ColAction, action);
        auto *rec = new QToolButton;
        rec->setText(QStringLiteral("⌨"));
        rec->setToolTip(tr("Record a key"));
        m_buttons->setCellWidget(r, ColRecord, rec);
        auto *turbo = new QDoubleSpinBox;
        turbo->setRange(0, 30);
        turbo->setDecimals(0);
        turbo->setSuffix(tr("/s"));
        turbo->setSpecialValueText(tr("off"));
        turbo->setToolTip(tr("Pressed this many times per second while the button is held"));
        m_buttons->setCellWidget(r, ColTurbo, turbo);
        auto *toggle = new QCheckBox;
        toggle->setToolTip(tr("A press holds the key down until the next press"));
        m_buttons->setCellWidget(r, ColToggle, toggle);
        connect(action, &QComboBox::currentTextChanged, this, [this, r] { storeButton(r); });
        connect(turbo, &QDoubleSpinBox::valueChanged, this, [this, r] { storeButton(r); });
        connect(toggle, &QCheckBox::toggled, this, [this, r] { storeButton(r); });
        connect(rec, &QToolButton::clicked, this, [this, r] { recordKey(r); });
    }
    m_buttons->resizeColumnsToContents();
    m_buttons->horizontalHeader()->setSectionResizeMode(ColAction, QHeaderView::Stretch);
    m_buttons->setMinimumHeight(220);
    outer->addWidget(m_buttons, 1);

    auto *sticks = new QHBoxLayout;
    for (int s = 0; s < 2; ++s) {
        StickUi &u = m_stick[s];
        u.box = new QGroupBox(s == 0 ? tr("Left stick") : tr("Right stick"));
        auto *f = new QFormLayout(u.box);
        u.mode = new QComboBox;
        u.mode->addItem(tr("(not set)"));
        u.mode->addItem(tr("nothing"), QStringLiteral("none"));
        u.mode->addItem(tr("moves the mouse"), QStringLiteral("mouse"));
        u.mode->addItem(tr("scrolls the wheel"), QStringLiteral("wheel"));
        u.mode->addItem(tr("arrow keys"), QStringLiteral("arrows"));
        u.mode->addItem(tr("W A S D"), QStringLiteral("wasd"));
        u.mode->addItem(tr("keys…"), QStringLiteral("keys"));
        u.speed = defaultSpin(0, 20000, 100, 0);
        u.speed->setToolTip(tr("Mouse: pixels per second at full tilt (default 1200). Wheel: steps per second (default 10)."));
        u.deadzone = defaultSpin(0, 0.9, 0.05, 2);
        u.deadzone->setToolTip(tr("Part of the range around the middle that is ignored (default 0.15)"));
        u.threshold = defaultSpin(0.1, 0.95, 0.05, 2);
        u.threshold->setToolTip(tr("Keys: how far the stick is pushed to press (default 0.5)"));
        u.keysRow = new QWidget;
        auto *kr = new QHBoxLayout(u.keysRow);
        kr->setContentsMargins(0, 0, 0, 0);
        static const char *const arrows[4] = {"↑", "↓", "←", "→"};
        for (int d = 0; d < 4; ++d) {
            u.dir[d] = new QLineEdit;
            u.dir[d]->setPlaceholderText(QString::fromUtf8(arrows[d]));
            u.dir[d]->setToolTip(tr("Key for %1; double-click to record").arg(QLatin1String(kDirKeys[d])));
            u.dir[d]->installEventFilter(this);
            kr->addWidget(u.dir[d]);
            connect(u.dir[d], &QLineEdit::textChanged, this, [this, s] { storeStick(s); });
        }
        f->addRow(tr("Does:"), u.mode);
        f->addRow(tr("Speed:"), u.speed);
        f->addRow(tr("Dead zone:"), u.deadzone);
        f->addRow(tr("Press at:"), u.threshold);
        f->addRow(tr("Keys:"), u.keysRow);
        connect(u.mode, &QComboBox::currentIndexChanged, this, [this, s] { storeStick(s); });
        for (QDoubleSpinBox *sp : {u.speed, u.deadzone, u.threshold})
            connect(sp, &QDoubleSpinBox::valueChanged, this, [this, s] { storeStick(s); });
        sticks->addWidget(u.box);
    }
    outer->addLayout(sticks);

    auto *jsonBox = new QGroupBox(tr("As written (JSON)"));
    auto *jl = new QVBoxLayout(jsonBox);
    m_json = new QPlainTextEdit;
    QFont mono(QStringLiteral("monospace"));
    mono.setStyleHint(QFont::Monospace);
    m_json->setFont(mono);
    m_json->setMaximumHeight(90);
    m_json->setPlaceholderText(QStringLiteral("{ }"));
    m_jsonError = new QLabel;
    m_jsonError->setStyleSheet(QStringLiteral("color: palette(bright-text); background: #b03030; padding: 2px"));
    m_jsonError->hide();
    jl->addWidget(m_json);
    jl->addWidget(m_jsonError);
    outer->addWidget(jsonBox);

    connect(m_passthrough, &QComboBox::currentIndexChanged, this, &PadLevelEditor::storePassthrough);
    connect(m_dpad, &QComboBox::currentIndexChanged, this, &PadLevelEditor::storeDpad);
    connect(m_layer, &QComboBox::currentIndexChanged, this, &PadLevelEditor::loadPage);
    connect(m_addLayer, &QPushButton::clicked, this, &PadLevelEditor::addLayer);
    connect(m_removeLayer, &QPushButton::clicked, this, &PadLevelEditor::removeLayer);
    connect(m_json, &QPlainTextEdit::textChanged, this, &PadLevelEditor::jsonEdited);

#ifdef TREBUCKET_HAVE_SDL
    m_padNote->setText(tr("Press a button on the gamepad to find its row."));
#else
    m_padNote->hide();
#endif
    rebuildLayers(QString());
    loadPage();
}

PadLevelEditor::~PadLevelEditor() = default;

void PadLevelEditor::setValue(const QJsonObject &level)
{
    m_level = level;
    m_loading = true;
    const QJsonValue pt = m_level.value(QLatin1String("passthrough"));
    m_passthrough->setCurrentIndex(pt.isBool() ? (pt.toBool() ? 2 : 1) : 0);
    m_loading = false;
    rebuildLayers(layer());
    loadPage();
    updateJsonBox();
}

void PadLevelEditor::setOtherLayers(const QStringList &layers)
{
    if (layers == m_otherLayers)
        return;
    m_otherLayers = layers;
    loadPage();
}

QString PadLevelEditor::layer() const { return m_layer->currentData().toString(); }

QJsonObject PadLevelEditor::layerObject() const
{
    const QString l = layer();
    if (l.isEmpty())
        return m_level;
    return m_level.value(QLatin1String("layers")).toObject().value(l).toObject();
}

void PadLevelEditor::setLayerObject(const QJsonObject &o)
{
    const QString l = layer();
    if (l.isEmpty()) {
        m_level = o;
        return;
    }
    QJsonObject ls = m_level.value(QLatin1String("layers")).toObject();
    ls.insert(l, o);
    m_level.insert(QStringLiteral("layers"), ls);
}

void PadLevelEditor::rebuildLayers(const QString &select)
{
    m_loading = true;
    m_layer->clear();
    m_layer->addItem(tr("Base mapping"), QString());
    const QStringList names = m_level.value(QLatin1String("layers")).toObject().keys();
    for (const QString &n : names)
        m_layer->addItem(tr("Layer \"%1\"").arg(n), n);
    m_layer->setCurrentIndex(qMax(0, m_layer->findData(select)));
    m_loading = false;
}

QStringList PadLevelEditor::layerChoices() const
{
    QStringList l = m_level.value(QLatin1String("layers")).toObject().keys();
    for (const QString &o : m_otherLayers)
        if (!l.contains(o))
            l << o;
    l.sort();
    return l;
}

void PadLevelEditor::loadPage()
{
    if (m_loading)
        return;
    m_loading = true;
    const bool base = layer().isEmpty();
    m_removeLayer->setEnabled(!base);
    m_passthrough->setEnabled(base);
    const QJsonObject o = layerObject();
    const QJsonObject buttons = o.value(QLatin1String("buttons")).toObject();
    const QStringList names = pad::mappableButtonNames();
    const QStringList layers = base ? layerChoices() : QStringList();
    for (int r = 0; r < names.size(); ++r) {
        const QJsonValue v = buttons.value(names.at(r));
        auto *action = static_cast<QComboBox *>(m_buttons->cellWidget(r, ColAction));
        action->clear();
        action->addItem(QString());
        action->addItem(QStringLiteral("none"));
        for (const QString &l : layers)
            action->addItem(QStringLiteral("layer ") + l);
        for (const char *d : {"disc next", "disc previous", "disc eject"})
            action->addItem(QLatin1String(d));
        action->setCurrentText(actionKeyText(v));
        const QJsonObject ao = v.toObject();
        static_cast<QDoubleSpinBox *>(m_buttons->cellWidget(r, ColTurbo))->setValue(ao.value(QLatin1String("turbo")).toDouble());
        static_cast<QCheckBox *>(m_buttons->cellWidget(r, ColToggle))->setChecked(ao.value(QLatin1String("toggle")).toBool());
    }
    m_dpad->setCurrentIndex(qMax(0, m_dpad->findData(o.value(QLatin1String("dpad")).toString())));
    if (!o.contains(QLatin1String("dpad")))
        m_dpad->setCurrentIndex(0);
    for (int s = 0; s < 2; ++s) {
        StickUi &u = m_stick[s];
        const QJsonValue v = o.value(QLatin1String(kStickKeys[s]));
        const QJsonObject so = v.toObject();
        QString mode = v.isString() ? v.toString() : so.value(QLatin1String("mode")).toString();
        bool anyDir = false;
        for (int d = 0; d < 4; ++d) {
            const QJsonValue dv = so.value(QLatin1String(kDirKeys[d]));
            u.dir[d]->setText(actionKeyText(dv));
            anyDir = anyDir || !dv.isUndefined();
        }
        if (v.isObject() && mode.isEmpty() && anyDir)
            mode = QStringLiteral("keys");
        const int i = v.isUndefined() ? 0 : m_stick[s].mode->findData(mode);
        u.mode->setCurrentIndex(qMax(0, i));
        const auto setSpin = [&so](QDoubleSpinBox *sp, const char *k) {
            sp->setValue(so.contains(QLatin1String(k)) ? so.value(QLatin1String(k)).toDouble() : sp->minimum());
        };
        setSpin(u.speed, "speed");
        setSpin(u.deadzone, "deadzone");
        setSpin(u.threshold, "threshold");
        const QString m = u.mode->currentData().toString();
        const bool moves = m == QLatin1String("mouse") || m == QLatin1String("wheel");
        const bool keys = m == QLatin1String("keys") || m == QLatin1String("arrows") || m == QLatin1String("wasd");
        u.speed->setEnabled(moves);
        u.deadzone->setEnabled(moves || keys);
        u.threshold->setEnabled(keys);
        u.keysRow->setEnabled(m == QLatin1String("keys"));
    }
    for (int r = 0; r < names.size(); ++r) {
        const QString t = static_cast<QComboBox *>(m_buttons->cellWidget(r, ColAction))->currentText().trimmed();
        const bool key = !t.isEmpty() && !t.startsWith(QLatin1String("layer")) && !t.startsWith(QLatin1String("disc "));
        m_buttons->cellWidget(r, ColTurbo)->setEnabled(key);
        m_buttons->cellWidget(r, ColToggle)->setEnabled(key);
    }
    m_loading = false;
}

void PadLevelEditor::storeButton(int row)
{
    if (m_loading)
        return;
    const QString name = pad::mappableButtonNames().at(row);
    auto *action = static_cast<QComboBox *>(m_buttons->cellWidget(row, ColAction));
    const QString t = action->currentText().trimmed();
    const double turbo = static_cast<QDoubleSpinBox *>(m_buttons->cellWidget(row, ColTurbo))->value();
    const bool toggle = static_cast<QCheckBox *>(m_buttons->cellWidget(row, ColToggle))->isChecked();
    QJsonObject o = layerObject();
    QJsonObject buttons = o.value(QLatin1String("buttons")).toObject();
    const bool isLayer = t.startsWith(QLatin1String("layer "));
    const bool isDisc = t.startsWith(QLatin1String("disc "));
    const std::optional<QJsonObject> disc = isDisc ? discAction(t) : std::nullopt;
    if (t.isEmpty()) {
        buttons.remove(name);
    } else if (isDisc) {
        if (disc)
            buttons.insert(name, *disc);
    } else if (isLayer) {
        buttons.insert(name, QJsonObject{{QStringLiteral("layer"), t.mid(6).trimmed()}});
    } else if (turbo <= 0 && !toggle) {
        buttons.insert(name, t);
    } else {
        QJsonObject a{{QStringLiteral("key"), t}};
        if (turbo > 0)
            a.insert(QStringLiteral("turbo"), turbo);
        if (toggle)
            a.insert(QStringLiteral("toggle"), true);
        buttons.insert(name, a);
    }
    if (buttons.isEmpty())
        o.remove(QStringLiteral("buttons"));
    else
        o.insert(QStringLiteral("buttons"), buttons);
    setLayerObject(o);
    const bool key = !t.isEmpty() && !isLayer && !isDisc;
    m_buttons->cellWidget(row, ColTurbo)->setEnabled(key);
    m_buttons->cellWidget(row, ColToggle)->setEnabled(key);
    QString err;
    bool bad = key && t != QLatin1String("none") && pad::parseCombo(t, &err).isEmpty();
    if (isDisc && !disc) {
        bad = true;
        err = tr("disc next, disc previous, disc eject or disc N, then optionally a drive letter (disc 2 e:)");
    }
    action->setStyleSheet(bad ? QStringLiteral("QComboBox { color: #c03030 }") : QString());
    action->setToolTip(bad ? err : QString());
    commit();
}

void PadLevelEditor::storeDpad()
{
    if (m_loading)
        return;
    QJsonObject o = layerObject();
    const QString d = m_dpad->currentData().toString();
    if (d.isEmpty())
        o.remove(QStringLiteral("dpad"));
    else
        o.insert(QStringLiteral("dpad"), d);
    setLayerObject(o);
    commit();
}

void PadLevelEditor::storeStick(int s)
{
    if (m_loading)
        return;
    StickUi &u = m_stick[s];
    const QString mode = u.mode->currentData().toString();
    QJsonObject o = layerObject();
    const QString key = QLatin1String(kStickKeys[s]);
    if (u.mode->currentIndex() == 0) {
        o.remove(key);
    } else {
        QJsonObject so;
        // arrows/wasd are shorthands; with a threshold they become keys.
        if (mode == QLatin1String("keys")) {
            so.insert(QStringLiteral("mode"), mode);
            for (int d = 0; d < 4; ++d)
                if (!u.dir[d]->text().trimmed().isEmpty())
                    so.insert(QLatin1String(kDirKeys[d]), u.dir[d]->text().trimmed());
        } else if (mode != QLatin1String("arrows") && mode != QLatin1String("wasd")) {
            so.insert(QStringLiteral("mode"), mode);
        }
        const bool moves = mode == QLatin1String("mouse") || mode == QLatin1String("wheel");
        const bool keys = mode == QLatin1String("keys") || mode == QLatin1String("arrows") || mode == QLatin1String("wasd");
        if (moves && !isDefault(u.speed))
            so.insert(QStringLiteral("speed"), u.speed->value());
        if ((moves || keys) && !isDefault(u.deadzone))
            so.insert(QStringLiteral("deadzone"), u.deadzone->value());
        if (keys && !isDefault(u.threshold))
            so.insert(QStringLiteral("threshold"), u.threshold->value());
        const bool shorthand = mode == QLatin1String("arrows") || mode == QLatin1String("wasd");
        if (shorthand && !so.isEmpty()) {
            static const char *const arrows[4] = {"up", "down", "left", "right"};
            static const char *const wasd[4] = {"w", "s", "a", "d"};
            so.insert(QStringLiteral("mode"), QStringLiteral("keys"));
            for (int d = 0; d < 4; ++d)
                so.insert(QLatin1String(kDirKeys[d]),
                          QLatin1String(mode == QLatin1String("arrows") ? arrows[d] : wasd[d]));
        }
        if (so.isEmpty())
            o.insert(key, mode);
        else if (so.size() == 1 && so.contains(QLatin1String("mode")) && mode != QLatin1String("keys"))
            o.insert(key, mode);
        else
            o.insert(key, so);
        u.speed->setEnabled(moves);
        u.deadzone->setEnabled(moves || keys);
        u.threshold->setEnabled(keys);
        u.keysRow->setEnabled(mode == QLatin1String("keys"));
    }
    setLayerObject(o);
    commit();
}

void PadLevelEditor::storePassthrough()
{
    if (m_loading)
        return;
    const QVariant v = m_passthrough->currentData();
    if (!v.isValid())
        m_level.remove(QStringLiteral("passthrough"));
    else
        m_level.insert(QStringLiteral("passthrough"), v.toBool());
    commit();
}

void PadLevelEditor::commit()
{
    updateJsonBox();
    Q_EMIT changed();
}

void PadLevelEditor::updateJsonBox()
{
    const bool was = m_loading;
    m_loading = true;
    m_json->setPlainText(m_level.isEmpty() ? QString()
                                           : QString::fromUtf8(QJsonDocument(m_level).toJson(QJsonDocument::Compact)));
    m_jsonError->hide();
    m_loading = was;
}

void PadLevelEditor::jsonEdited()
{
    if (m_loading)
        return;
    const QString t = m_json->toPlainText().trimmed();
    QJsonObject o;
    if (!t.isEmpty()) {
        QJsonParseError pe;
        const QJsonDocument d = QJsonDocument::fromJson(t.toUtf8(), &pe);
        if (pe.error != QJsonParseError::NoError || !d.isObject()) {
            m_jsonError->setText(pe.error != QJsonParseError::NoError
                                     ? tr("Not valid JSON (%1 at %2); the last valid content is used.").arg(pe.errorString()).arg(pe.offset)
                                     : tr("Must be a JSON object; the last valid content is used."));
            m_jsonError->show();
            return;
        }
        o = d.object();
    }
    m_jsonError->hide();
    m_level = o;
    m_loading = true;
    const QJsonValue pt = m_level.value(QLatin1String("passthrough"));
    m_passthrough->setCurrentIndex(pt.isBool() ? (pt.toBool() ? 2 : 1) : 0);
    m_loading = false;
    rebuildLayers(layer());
    loadPage();
    Q_EMIT changed();
}

void PadLevelEditor::recordKey(int row)
{
    const QString combo = recordKeyCombo(this, pad::mappableButtonNames().at(row));
    if (combo.isEmpty())
        return;
    static_cast<QComboBox *>(m_buttons->cellWidget(row, ColAction))->setCurrentText(combo);
}

void PadLevelEditor::recordStickKey(int s, int dir)
{
    const QString combo = recordKeyCombo(this, QStringLiteral("%1 %2")
                                                   .arg(s == 0 ? tr("Left stick") : tr("Right stick"),
                                                        QLatin1String(kDirKeys[dir])));
    if (!combo.isEmpty())
        m_stick[s].dir[dir]->setText(combo);
}

bool PadLevelEditor::eventFilter(QObject *obj, QEvent *e)
{
    if (e->type() == QEvent::MouseButtonDblClick)
        for (int s = 0; s < 2; ++s)
            for (int d = 0; d < 4; ++d)
                if (obj == m_stick[s].dir[d]) {
                    recordStickKey(s, d);
                    return true;
                }
    return QWidget::eventFilter(obj, e);
}

void PadLevelEditor::addLayer()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Add layer"),
                                               tr("Name of the layer (a button with the action \"layer <name>\" "
                                                  "puts it on top while held):"),
                                               QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || name.isEmpty())
        return;
    QJsonObject ls = m_level.value(QLatin1String("layers")).toObject();
    if (!ls.contains(name))
        ls.insert(name, QJsonObject());
    m_level.insert(QStringLiteral("layers"), ls);
    rebuildLayers(name);
    loadPage();
    commit();
}

void PadLevelEditor::removeLayer()
{
    const QString l = layer();
    if (l.isEmpty())
        return;
    if (QMessageBox::question(this, tr("Remove layer"), tr("Remove the layer \"%1\" of this level?").arg(l))
        != QMessageBox::Yes)
        return;
    QJsonObject ls = m_level.value(QLatin1String("layers")).toObject();
    ls.remove(l);
    if (ls.isEmpty())
        m_level.remove(QStringLiteral("layers"));
    else
        m_level.insert(QStringLiteral("layers"), ls);
    rebuildLayers(QString());
    loadPage();
    commit();
}

void PadLevelEditor::padButton(int b, bool down)
{
    if (!down)
        return;
    const QString name = pad::buttonName(pad::Button(b));
    const int row = int(pad::mappableButtonNames().indexOf(name));
    if (row < 0)
        return;
    m_buttons->selectRow(row);
    m_buttons->scrollToItem(m_buttons->item(row, ColButton));
}

void PadLevelEditor::updateLabels()
{
#ifdef TREBUCKET_HAVE_SDL
    m_labels = m_reader ? m_reader->labels() : QVariantMap();
#endif
    // Positional names, with what the pad in use prints on them (the
    // label keys are the button names).
    const QStringList names = pad::mappableButtonNames();
    for (int r = 0; r < names.size(); ++r) {
        const QString label = m_labels.value(names.at(r)).toString();
        m_buttons->item(r, ColButton)->setText(label.isEmpty() || label.compare(names.at(r), Qt::CaseInsensitive) == 0
                                                   ? names.at(r)
                                                   : QStringLiteral("%1  %2").arg(names.at(r), label));
    }
    m_buttons->resizeColumnToContents(ColButton);
}

void PadLevelEditor::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
#ifdef TREBUCKET_HAVE_SDL
    if (m_reader || QGuiApplication::platformName() == QLatin1String("offscreen"))
        return;
    m_reader = new pad::SdlReader(this);
    QString err;
    if (!m_reader->start(&err)) {
        m_padNote->setText(tr("Gamepads cannot be read: %1").arg(err));
        delete m_reader;
        m_reader = nullptr;
        return;
    }
    m_reader->setInterval(16);
    connect(m_reader, &pad::SdlReader::button, this, &PadLevelEditor::padButton);
    connect(m_reader, &pad::SdlReader::labelsChanged, this, &PadLevelEditor::updateLabels);
    updateLabels();
#endif
}

void PadLevelEditor::hideEvent(QHideEvent *e)
{
    QWidget::hideEvent(e);
#ifdef TREBUCKET_HAVE_SDL
    // SDL stays open only while the editor is on screen.
    delete m_reader;
    m_reader = nullptr;
#endif
}

} // namespace tb
