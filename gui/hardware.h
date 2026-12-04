// The launcher's Hardware page (printers from parts: host/core/src/hw, hw-config-design.md): the
// printer's machine file as a tree - boards, their chips, the parts on each chip's pins - and a
// pin table per chip (each pin as the chip names it, with what it can be: "PB7 · I2C0 SDA"), with
// the changes the design's phase 3/4 slice has: Add part…, Take out, printer.cfg….
//
// After a change the design's question (2.5) is asked: update printer.cfg? Shown with what would
// change in it and what is left; yes backs the old files up beside them and writes - through adb
// while the printer runs, into its storage while it is off. The work is never on the window's thread.
#pragma once
#include "widgets.h"

class HardwarePage : public QWidget
{
public:
    explicit HardwarePage(QWidget *parent = nullptr) : QWidget(parent)
    {
        auto *l = new QVBoxLayout(this);
        lead = new QLabel;
        lead->setWordWrap(true);
        l->addWidget(lead);
        auto *split = new QSplitter(Qt::Vertical);
        tree = new QTreeWidget;
        tree->setHeaderLabels({tr("Part"), tr("What"), tr("Wired to")});
        tree->setRootIsDecorated(true);
        tree->setAlternatingRowColors(true);
        tree->header()->setStretchLastSection(true);
        split->addWidget(tree);
        pins = new QTreeWidget;
        pins->setHeaderLabels({tr("Pin"), tr("Can be"), tr("In printer.cfg"), tr("On it")});
        pins->setRootIsDecorated(true);
        pins->setAlternatingRowColors(true);
        pins->setSelectionMode(QAbstractItemView::NoSelection);
        pins->header()->setStretchLastSection(true);
        auto *pinBox = new QWidget;
        auto *pl = new QVBoxLayout(pinBox);
        pl->setContentsMargins(0, 0, 0, 0);
        freeOnly = new QCheckBox(tr("Free pins only"));
        pl->addWidget(freeOnly);
        pl->addWidget(pins, 1);
        split->addWidget(pinBox);
        split->setSizes({360, 240});
        l->addWidget(split, 1);
        auto *row = new QHBoxLayout;
        addB = new QPushButton(themed("list-add", QStyle::SP_FileDialogNewFolder), tr("Add part…"));
        addB->setToolTip(tr("A thermistor, a further heater or a fan on free pins: wired in the simulated printer from its next start"));
        removeB = new QPushButton(themed("list-remove", QStyle::SP_DialogCloseButton), tr("Take out"));
        removeB->setToolTip(tr("Take the chosen part out of the printer"));
        cfgB = new QPushButton(tr("printer.cfg…"));
        cfgB->setToolTip(tr("What printer.cfg says against the hardware: update it, or put a backup back"));
        row->addWidget(addB);
        row->addWidget(removeB);
        row->addStretch(1);
        row->addWidget(cfgB);
        l->addLayout(row);
        said = new QLabel;
        said->setWordWrap(true);
        said->setTextInteractionFlags(Qt::TextSelectableByMouse);
        l->addWidget(said);
        connect(tree, &QTreeWidget::itemSelectionChanged, this, [this] { enable(); });
        connect(freeOnly, &QCheckBox::toggled, this, [this] { showPins(); });
        connect(addB, &QPushButton::clicked, this, [this] { add(); });
        connect(removeB, &QPushButton::clicked, this, [this] { takeOut(); });
        connect(cfgB, &QPushButton::clicked, this, [this] { config(); });
        enable();
    }

    // The printer's hardware, fetched anew.
    void load(const QString &printer)
    {
        if (printer != id)
            said->clear();
        id = printer;
        QByteArray i = id.toUtf8();
        QString asked = id;
        lead->setText(tr("Reading the printer's hardware…"));
        async(this, [i] { return take(nvm_hw_view_json(i.constData())); }, [this, asked](const QJsonObject &r) {
            if (asked == id)
                show(r);
        });
    }

private:
    static QFont bold(QFont f)
    {
        f.setBold(true);
        return f;
    }

    // "nozzle:PB7" -> "PB7 · I2C0 SDA", from the pin table
    QString pinText(const QString &ref) const
    {
        const QString chip = ref.section(':', 0, 0), pin = ref.section(':', 1);
        for (const auto &c : data["pins"].toArray()) {
            if (c.toObject()["chip"].toString() != chip)
                continue;
            for (const auto &p : c.toObject()["pins"].toArray()) {
                const QJsonObject o = p.toObject();
                if (o["pin"].toString() == pin)
                    return o["function"].toString().isEmpty() ? pin : QStringLiteral("%1 · %2").arg(pin, o["function"].toString());
            }
        }
        return pin;
    }

    // a part's wiring on one chip: "step PC2, dir PB9"
    static void wiring(const QJsonValue &v, const QString &field, QList<QPair<QString, QString>> &out)
    {
        if (v.isString()) {
            const QString s = v.toString();
            static const QRegularExpression ref(QStringLiteral("^[a-z][a-z0-9_]*:P[A-Z][0-9]{1,2}$"));
            if (ref.match(s).hasMatch())
                out << qMakePair(field, s);
        } else if (v.isArray()) {
            const QJsonArray a = v.toArray();
            for (qsizetype i = 0; i < a.size(); i++)
                wiring(a[i], QStringLiteral("%1[%2]").arg(field).arg(i), out);
        } else if (v.isObject()) {
            const QJsonObject o = v.toObject();
            for (auto it = o.begin(); it != o.end(); ++it)
                wiring(it.value(), field.isEmpty() ? it.key() : field + "." + it.key(), out);
        }
    }

    void show(const QJsonObject &r)
    {
        data = r;
        tree->clear();
        if (!r["ok"].toBool()) {
            lead->setText(r["error"].toString());
            pins->clear();
            enable();
            return;
        }
        const bool running = r["running"].toBool();
        QString t = r["own"].toBool() ? tr("The printer's hardware, as its machine file (hardware.json) has it.")
                                      : tr("This printer has no machine file yet: what is shown is made from its description. The first change makes its own.");
        t += " " + (r["follows"].toBool() ? tr("The simulated printer is built from it at each start.")
                                          : tr("The simulated printer is still built from printer.cfg; a change here switches it to the machine file."));
        if (running)
            t += " " + tr("It is running: a change is in the simulated printer from its next start.");
        lead->setText(t);
        const QJsonObject f = r["file"].toObject();
        const QJsonArray parts = f["parts"].toArray();
        QSet<QString> placed;
        auto group = [this](QTreeWidgetItem *parent, const QStringList &cols) {
            auto *g = parent ? new QTreeWidgetItem(parent, cols) : new QTreeWidgetItem(tree, cols);
            g->setFont(0, bold(g->font(0)));
            g->setFlags(Qt::ItemIsEnabled);
            return g;
        };
        auto partItem = [this](QTreeWidgetItem *parent, const QJsonObject &p, const QString &where) {
            QString what = p["kind"].toString();
            if (!p["use"].toString().isEmpty())
                what += " " + p["use"].toString();
            if (!p["part"].toString().isEmpty())
                what += " (" + p["part"].toString() + ")";
            auto *it = new QTreeWidgetItem(parent, {p["id"].toString(), what, where});
            it->setData(0, Qt::UserRole, p["id"].toString());
            it->setToolTip(2, where);
            if (p.contains("klipper"))
                it->setToolTip(0, tr("Added here: printer.cfg section [%1]").arg(p["klipper"].toObject()["section"].toString()));
            return it;
        };
        for (const auto &bv : f["boards"].toArray()) {
            const QJsonObject b = bv.toObject();
            auto *bi = group(nullptr, {tr("Board %1").arg(b["id"].toString()), b["part"].toString(), b["host"].toBool() ? tr("runs Linux and Klipper") : QString()});
            for (const auto &cv : b["chips"].toArray()) {
                const QJsonObject c = cv.toObject();
                const QString cid = c["id"].toString();
                QString line;
                for (const auto &lv : f["links"].toArray())
                    if (lv.toObject()["to"].toString() == cid && lv.toObject()["via"].toString() != "rs485")
                        line = QStringLiteral("%1 (%2)").arg(lv.toObject()["via"].toString(), lv.toObject()["serial"].toString());
                auto *ci = group(bi, {tr("Chip %1").arg(cid), QStringLiteral("%1, %2").arg(c["family"].toString().toUpper(), c["run"].toString()),
                                      line.isEmpty() ? c["firmware"].toString() : tr("%1, line %2").arg(c["firmware"].toString(), line)});
                for (const auto &pv : parts) {
                    const QJsonObject p = pv.toObject();
                    if (p["empty"].toBool())
                        continue;
                    QList<QPair<QString, QString>> w;
                    wiring(p["sim"], QString(), w);
                    QStringList here;
                    for (const auto &x : w)
                        if (x.second.section(':', 0, 0) == cid)
                            here << QStringLiteral("%1 %2").arg(x.first, pinText(x.second));
                    if (here.isEmpty())
                        continue;
                    placed.insert(p["id"].toString());
                    partItem(ci, p, here.join(", "));
                }
            }
        }
        QTreeWidgetItem *rest = nullptr;
        for (const auto &pv : parts) {
            const QJsonObject p = pv.toObject();
            if (p["empty"].toBool() || placed.contains(p["id"].toString()))
                continue;
            if (!rest)
                rest = group(nullptr, {tr("On no chip's pins")});
            partItem(rest, p, QString());
        }
        if (!f["attachments"].toArray().isEmpty()) {
            auto *g = group(nullptr, {tr("Attached"), QString(), tr("scribbler attach / the USB page")});
            for (const auto &av : f["attachments"].toArray()) {
                const QJsonObject a = av.toObject();
                QStringList p;
                for (const auto &x : a["pins"].toArray())
                    p << pinText(x.toString());
                new QTreeWidgetItem(g, {a["record"].toObject()["name"].toString(), QStringLiteral("%1 %2").arg(a["kind"].toString(), a["record"].toObject()["type"].toString()), p.join(", ")});
            }
        }
        if (!f["notes"].toArray().isEmpty()) {
            auto *g = group(nullptr, {tr("Guessed, because no file says")});
            for (const auto &v : f["notes"].toArray()) {
                auto *it = new QTreeWidgetItem(g, {v.toString()});
                it->setFirstColumnSpanned(true);
            }
            g->setExpanded(false);
        }
        QStringList issues;
        for (const auto &v : r["issues"].toArray())
            issues << QStringLiteral("%1: %2: %3").arg(v.toObject()["level"].toString(), v.toObject()["at"].toString(), v.toObject()["what"].toString());
        for (int i = 0; i < tree->topLevelItemCount(); i++) {
            auto *top = tree->topLevelItem(i);
            if (top->text(0) != tr("Guessed, because no file says")) {
                top->setExpanded(true);
                for (int j = 0; j < top->childCount(); j++)
                    top->child(j)->setExpanded(true);
            }
        }
        tree->resizeColumnToContents(0);
        tree->resizeColumnToContents(1);
        if (!issues.isEmpty())
            said->setText(issues.join("\n"));
        showPins();
        enable();
    }

    void showPins()
    {
        pins->clear();
        for (const auto &cv : data["pins"].toArray()) {
            const QJsonObject c = cv.toObject();
            auto *ci = new QTreeWidgetItem(pins, {tr("Chip %1").arg(c["chip"].toString()), QStringLiteral("%1 on %2").arg(c["family"].toString().toUpper(), c["board"].toString()),
                                                  tr("as %1").arg(c["cfg_name"].toString())});
            ci->setFont(0, bold(ci->font(0)));
            for (const auto &pv : c["pins"].toArray()) {
                const QJsonObject p = pv.toObject();
                QStringList on;
                for (const auto &x : p["parts"].toArray())
                    on << x.toString();
                const bool used = !on.isEmpty() || p["in_config"].toBool();
                if (freeOnly->isChecked() && used)
                    continue;
                auto *it = new QTreeWidgetItem(ci, {p["pin"].toString(), p["function"].toString(), p["in_config"].toBool() ? tr("used") : QString(), on.join(", ")});
                it->setToolTip(0, p["cfg"].toString());
                if (!used)
                    it->setForeground(3, palette().placeholderText());
            }
            ci->setExpanded(true);
        }
        pins->resizeColumnToContents(0);
        pins->resizeColumnToContents(1);
    }

    QString chosenPart() const
    {
        auto *it = tree->currentItem();
        return it ? it->data(0, Qt::UserRole).toString() : QString();
    }

    void enable()
    {
        const bool ok = data["ok"].toBool() && !busy;
        addB->setEnabled(ok);
        cfgB->setEnabled(ok);
        removeB->setEnabled(ok && !chosenPart().isEmpty());
    }

    // The free pins, as printer.cfg writes them, for a field: (text, shown as)
    QList<QPair<QString, QString>> freePins(bool analog) const
    {
        QList<QPair<QString, QString>> out;
        for (const auto &cv : data["pins"].toArray())
            for (const auto &pv : cv.toObject()["pins"].toArray()) {
                const QJsonObject p = pv.toObject();
                if (!p["parts"].toArray().isEmpty() || p["in_config"].toBool() || p["cfg"].toString().isEmpty())
                    continue;
                if (analog && !p["function"].toString().contains("ADC"))
                    continue;
                out << qMakePair(p["cfg"].toString(), p["function"].toString().isEmpty() ? p["cfg"].toString() : QStringLiteral("%1 · %2").arg(p["cfg"].toString(), p["function"].toString()));
            }
        return out;
    }

    void add()
    {
        QDialog d(this);
        d.setWindowTitle(tr("Add a part"));
        auto *l = new QVBoxLayout(&d);
        auto *which = new QComboBox;
        for (const auto &v : data["templates"].toArray())
            which->addItem(v.toObject()["name"].toString(), v.toObject()["id"].toString());
        l->addWidget(which);
        auto *about = new QLabel;
        about->setWordWrap(true);
        l->addWidget(about);
        auto *formBox = new QWidget;
        l->addWidget(formBox);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("Add"));
        l->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        QHash<QString, std::function<QString()>> fields;
        auto build = [&] {
            fields.clear();
            delete formBox->layout();
            for (auto *w : formBox->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly))
                delete w;
            auto *form = new QFormLayout(formBox);
            QJsonObject t;
            for (const auto &v : data["templates"].toArray())
                if (v.toObject()["id"].toString() == which->currentData().toString())
                    t = v.toObject();
            about->setText(t["about"].toString());
            for (const auto &pv : t["params"].toArray()) {
                const QJsonObject p = pv.toObject();
                const QString what = p["what"].toString(), key = p["key"].toString(), def = p["default"].toString();
                if (what == "pin" || what == "pin?" || what == "analog") {
                    auto *c = new QComboBox;
                    if (what == "pin?")
                        c->addItem(tr("none"), QString());
                    for (const auto &x : freePins(what == "analog"))
                        c->addItem(x.second, x.first);
                    c->setEditable(true);
                    form->addRow(p["label"].toString() + ":", c);
                    fields[key] = [c] {
                        // a pin typed by hand, or the one chosen
                        const int i = c->findText(c->currentText());
                        return i >= 0 ? c->itemData(i).toString() : c->currentText().section(QStringLiteral(" · "), 0, 0).trimmed();
                    };
                } else if (what == "thermistor" || what.contains('|')) {
                    auto *c = new QComboBox;
                    const QJsonArray kinds = data["thermistor_types"].toArray();
                    const QStringList choices = what == "thermistor" ? [&] { QStringList s; for (const auto &k : kinds) s << k.toString(); return s; }() : what.split('|');
                    c->addItems(choices);
                    c->setCurrentText(def);
                    form->addRow(p["label"].toString() + ":", c);
                    fields[key] = [c] { return c->currentText(); };
                } else {
                    auto *e = new QLineEdit(def);
                    form->addRow(p["label"].toString() + ":", e);
                    fields[key] = [e] { return e->text().trimmed(); };
                }
            }
        };
        connect(which, &QComboBox::currentIndexChanged, &d, [&] { build(); });
        build();
        if (d.exec() != QDialog::Accepted)
            return;
        QJsonObject values;
        for (auto it = fields.begin(); it != fields.end(); ++it)
            values[it.key()] = it.value()();
        change(QJsonObject{{"op", "add"}, {"template", which->currentData().toString()}, {"values", values}});
    }

    void takeOut()
    {
        const QString part = chosenPart();
        if (part.isEmpty())
            return;
        if (QMessageBox::question(this, tr("Take out"), tr("Take %1 out of the printer?").arg(part)) != QMessageBox::Yes)
            return;
        change(QJsonObject{{"op", "remove"}, {"part", part}});
    }

    void change(const QJsonObject &op)
    {
        QByteArray i = id.toUtf8(), o = QJsonDocument(op).toJson(QJsonDocument::Compact);
        busy = true;
        enable();
        said->setText(tr("Changing the hardware…"));
        async(this, [i, o] { return take(nvm_hw_change_json(i.constData(), o.constData())); }, [this](const QJsonObject &r) {
            busy = false;
            if (!r["ok"].toBool()) {
                said->setText(r["error"].toString());
                QMessageBox::warning(this, tr("Hardware"), r["error"].toString());
                enable();
                return;
            }
            QStringList t{r["did"].toString()};
            for (const auto &n : r["notes"].toArray())
                t << n.toString();
            said->setText(t.join("\n"));
            load(id);
            ask(r["printer_cfg"].toObject(), t.join("\n"), false);
        });
    }

    // The design's question: printer.cfg updated to say what the hardware says?
    void ask(const QJsonObject &plan, const QString &did, bool offerBackups)
    {
        QDialog d(this);
        d.setWindowTitle(tr("printer.cfg"));
        auto *l = new QVBoxLayout(&d);
        QStringList changes;
        for (const auto &c : plan["changes"].toArray())
            changes << c.toString();
        d.resize(720, changes.isEmpty() ? 160 : 520);
        QString head = did.isEmpty() ? QString() : did.toHtmlEscaped().replace("\n", "<br>") + "<br><br>";
        const bool can = plan["why_not"].isNull() || plan["why_not"].isUndefined();
        if (changes.isEmpty())
            head += tr("printer.cfg says what the hardware says already.");
        else if (!can)
            head += tr("printer.cfg would have to change, and it cannot be written now: %1<br>These are the changes to make by hand:").arg(plan["why_not"].toString().toHtmlEscaped());
        else
            head += tr("Update printer.cfg for this? Everything this program understands is updated; the old files are backed up beside them first. It is written %1.")
                        .arg(plan["via"].toString() == "adb" ? tr("into the running printer, through adb") : tr("into the printer's storage"));
        auto *h = new QLabel(head);
        h->setWordWrap(true);
        h->setTextFormat(Qt::RichText);
        l->addWidget(h);
        if (!changes.isEmpty()) {
            auto *text = new QPlainTextEdit;
            text->setReadOnly(true);
            text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
            QStringList body = changes;
            const QJsonObject diff = plan["difference"].toObject();
            for (auto it = diff.begin(); it != diff.end(); ++it) {
                body << QString() << it.key() + ":";
                for (const auto &x : it.value().toArray())
                    body << "  " + x.toString();
            }
            text->setPlainText(body.join("\n"));
            l->addWidget(text, 1);
        }
        const QJsonArray left = plan["left"].toArray();
        if (!left.isEmpty()) {
            QStringList ls;
            for (const auto &x : left)
                ls << x.toString();
            auto *lb = new QLabel(tr("Left as they are: %n part(s) whose printer.cfg section this program does not know.", nullptr, left.size()));
            lb->setToolTip(ls.join("\n"));
            lb->setWordWrap(true);
            l->addWidget(lb);
        }
        auto *buttons = new QDialogButtonBox;
        QPushButton *yes = nullptr, *back = nullptr;
        if (!changes.isEmpty() && can) {
            yes = buttons->addButton(tr("Update printer.cfg"), QDialogButtonBox::AcceptRole);
            buttons->addButton(tr("Not now"), QDialogButtonBox::RejectRole);
        } else {
            buttons->addButton(QDialogButtonBox::Close);
        }
        if (offerBackups)
            back = buttons->addButton(tr("Put a backup back…"), QDialogButtonBox::ActionRole);
        connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        bool restore = false;
        if (back)
            connect(back, &QPushButton::clicked, &d, [&] { restore = true; d.reject(); });
        l->addWidget(buttons);
        const bool go = d.exec() == QDialog::Accepted && yes;
        if (restore)
            return backups();
        if (go)
            act("apply");
    }

    void config()
    {
        QByteArray i = id.toUtf8();
        said->setText(tr("Reading printer.cfg…"));
        async(this, [i] { return take(nvm_hw_config_json(i.constData(), "plan")); }, [this](const QJsonObject &r) {
            said->clear();
            if (!r["ok"].toBool())
                return (void)QMessageBox::warning(this, tr("printer.cfg"), r["error"].toString());
            ask(r, QString(), true);
        });
    }

    void backups()
    {
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_hw_config_json(i.constData(), "backups")); }, [this](const QJsonObject &r) {
            QStringList items, stamps;
            for (const auto &v : r["backups"].toArray()) {
                const QJsonObject b = v.toObject();
                QStringList ch;
                for (const auto &c : b["changes"].toArray())
                    ch << c.toString();
                items << QStringLiteral("%1 - before: %2").arg(b["backup"].toString(), ch.join("; "));
                stamps << b["backup"].toString();
            }
            if (items.isEmpty())
                return (void)QMessageBox::information(this, tr("printer.cfg"), tr("No backups of printer.cfg made here yet."));
            bool ok = false;
            const QString got = QInputDialog::getItem(this, tr("Put a backup back"), tr("printer.cfg as it was before:"), items, 0, false, &ok);
            if (ok)
                act("restore:" + stamps.value(items.indexOf(got)));
        });
    }

    void act(const QString &what)
    {
        QByteArray i = id.toUtf8(), w = what.toUtf8();
        busy = true;
        enable();
        said->setText(tr("Writing printer.cfg…"));
        async(this, [i, w] { return take(nvm_hw_config_json(i.constData(), w.constData())); }, [this](const QJsonObject &r) {
            busy = false;
            if (!r["ok"].toBool()) {
                said->setText(r["error"].toString());
                QMessageBox::warning(this, tr("printer.cfg"), r["error"].toString());
            } else {
                QStringList written, backs;
                for (const auto &x : r["written"].toArray())
                    written << x.toString();
                for (const auto &x : r["backups"].toArray())
                    backs << x.toString();
                said->setText(written.isEmpty() ? r["note"].toString()
                                                : tr("Written: %1 (backed up beside it: %2) - %3.").arg(written.join(", "), backs.join(", "), r["note"].toString()));
                // (which pins printer.cfg uses now)
                load(id);
            }
            enable();
        });
    }

    QString id;
    QJsonObject data;
    bool busy = false;
    QLabel *lead, *said;
    QTreeWidget *tree, *pins;
    QCheckBox *freeOnly;
    QPushButton *addB, *removeB, *cfgB;
};
