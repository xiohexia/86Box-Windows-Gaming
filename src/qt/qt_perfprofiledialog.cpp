/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Non-modal Tools -> Performance Profile dialog for one-click
 *          self-symbolized performance & host environment captures.
 */
#include "qt_perfprofiledialog.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

extern "C" {
#include <86box/perf_capture.h>
}

PerfProfileDialog::PerfProfileDialog(QWidget *parent)
    : QDialog(parent)
    , wasActive(false)
{
    setWindowTitle(tr("Performance Profile & Diagnostics"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(760, 560);

    auto *mainLayout = new QVBoxLayout(this);

    auto *infoLbl = new QLabel(
        tr("Captures host environment (CPU, Windows Power Plan, Large Pages, Renderer, Vulkan GPU), "
           "sanitized VM config (no private keys/hostnames), per-second CPU %, Radeon telemetry, and "
           "self-symbolized 1 kHz callstacks. Zero overhead when idle.\n"
           "Tip: This window stays non-modal — click Start Capture, then interact with your VM to reproduce lag."),
        this);
    infoLbl->setWordWrap(true);
    mainLayout->addWidget(infoLbl);

    auto *ctrlRow = new QHBoxLayout();
    ctrlRow->addWidget(new QLabel(tr("Duration:"), this));

    comboDuration = new QComboBox(this);
    comboDuration->addItem(tr("10 seconds"), 10);
    comboDuration->addItem(tr("15 seconds (Recommended)"), 15);
    comboDuration->addItem(tr("30 seconds"), 30);
    comboDuration->addItem(tr("60 seconds"), 60);
    comboDuration->addItem(tr("Manual (Stop when ready)"), 0);
    comboDuration->setCurrentIndex(1);
    ctrlRow->addWidget(comboDuration);

    btnToggle = new QPushButton(tr("Start Capture"), this);
    btnToggle->setMinimumWidth(140);
    ctrlRow->addWidget(btnToggle);
    ctrlRow->addStretch();
    mainLayout->addLayout(ctrlRow);

    lblStatus = new QLabel(tr("Status: Idle (zero overhead)"), this);
    lblStatus->setStyleSheet(QStringLiteral("font-weight: bold;"));
    mainLayout->addWidget(lblStatus);

    lblPath = new QLabel(this);
    lblPath->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lblPath->setStyleSheet(QStringLiteral("color: #555;"));
    mainLayout->addWidget(lblPath);

    txtPreview = new QPlainTextEdit(this);
    txtPreview->setReadOnly(true);
    txtPreview->setLineWrapMode(QPlainTextEdit::NoWrap);
    txtPreview->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    txtPreview->setPlaceholderText(tr("Click Start Capture to generate a shareable performance profile report..."));
    mainLayout->addWidget(txtPreview, 1);

    auto *btnRow = new QHBoxLayout();
    btnCopy      = new QPushButton(tr("Copy Report to Clipboard"), this);
    btnOpenDir   = new QPushButton(tr("Open Report Folder"), this);
    auto *btnClose = new QPushButton(tr("Close"), this);
    btnCopy->setEnabled(false);
    btnOpenDir->setEnabled(false);
    btnRow->addWidget(btnCopy);
    btnRow->addWidget(btnOpenDir);
    btnRow->addStretch();
    btnRow->addWidget(btnClose);
    mainLayout->addLayout(btnRow);

    connect(btnToggle, &QPushButton::clicked, this, &PerfProfileDialog::onToggleCapture);
    connect(btnCopy, &QPushButton::clicked, this, &PerfProfileDialog::onCopyReport);
    connect(btnOpenDir, &QPushButton::clicked, this, &PerfProfileDialog::onOpenFolder);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::close);

    pollTimer = new QTimer(this);
    connect(pollTimer, &QTimer::timeout, this, &PerfProfileDialog::pollStatus);
    pollTimer->start(250);
    pollStatus();
}

PerfProfileDialog::~PerfProfileDialog() = default;

void
PerfProfileDialog::onToggleCapture()
{
    perf_capture_status_t st;
    perf_capture_get_status(&st);

    if (st.active) {
        char out[512] = "";
        perf_capture_stop(out, sizeof(out));
        if (out[0] != '\0')
            loadReportPreview(QString::fromUtf8(out));
    } else {
        int secs = comboDuration->currentData().toInt();
        if (perf_capture_start(secs, nullptr)) {
            txtPreview->setPlainText(tr("Recording performance profile... interact with your VM now!"));
            btnCopy->setEnabled(false);
            lastLoadedPath.clear();
        }
    }
    pollStatus();
}

void
PerfProfileDialog::onCopyReport()
{
    const QString text = txtPreview->toPlainText();
    if (text.isEmpty())
        return;
    if (auto *cb = QApplication::clipboard()) {
        cb->setText(text);
        lblStatus->setText(tr("Status: Report copied to clipboard (%1 KB) — ready to paste!").arg(text.size() / 1024.0, 0, 'f', 1));
    }
}

void
PerfProfileDialog::onOpenFolder()
{
    if (lastLoadedPath.isEmpty())
        return;
    const QFileInfo fi(lastLoadedPath);
    QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absolutePath()));
}

void
PerfProfileDialog::loadReportPreview(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return;
    const QString content = QString::fromUtf8(f.readAll());
    f.close();

    txtPreview->setPlainText(content);
    lastLoadedPath = path;
    lblPath->setText(tr("Saved report: %1").arg(QDir::toNativeSeparators(path)));
    btnCopy->setEnabled(!content.isEmpty());
    btnOpenDir->setEnabled(true);
}

void
PerfProfileDialog::pollStatus()
{
    perf_capture_status_t st;
    perf_capture_get_status(&st);

    if (st.active) {
        wasActive = true;
        btnToggle->setText(tr("Stop & Save Now"));
        comboDuration->setEnabled(false);

        QString durStr = (st.target_sec > 0)
                             ? QStringLiteral("%1 / %2 s").arg(st.elapsed_sec).arg(st.target_sec)
                             : QStringLiteral("%1 s (manual)").arg(st.elapsed_sec);
        QString cpuStr = (st.last_cpu_pct >= 0)
                             ? tr(" | CPU %1% (min %2%, max %3%)").arg(st.last_cpu_pct).arg(st.min_cpu_pct).arg(st.max_cpu_pct)
                             : QString();
        QString radStr = (st.radeon_lines > 0)
                             ? tr(" | Radeon ticks: %1").arg(st.radeon_lines)
                             : QString();
        lblStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: #1565c0;"));
        lblStatus->setText(tr("Recording... %1%2%3").arg(durStr, cpuStr, radStr));
    } else {
        btnToggle->setText(tr("Start Capture"));
        comboDuration->setEnabled(true);

        const QString p = QString::fromUtf8(st.last_path);
        if (st.has_completed && !p.isEmpty() && p != lastLoadedPath) {
            loadReportPreview(p);
        }
        if (wasActive && st.has_completed) {
            wasActive = false;
            lblStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: #2e7d32;"));
            lblStatus->setText(tr("Capture complete! Click 'Copy Report to Clipboard' or open the saved .txt file."));
            raise();
        } else if (!st.has_completed) {
            lblStatus->setStyleSheet(QStringLiteral("font-weight: bold;"));
            lblStatus->setText(tr("Status: Idle (zero overhead)"));
        }
    }
}
