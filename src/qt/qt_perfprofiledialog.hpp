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
#ifndef QT_PERFPROFILEDIALOG_HPP
#define QT_PERFPROFILEDIALOG_HPP

#include <QDialog>
#include <QString>

class QComboBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTimer;

class PerfProfileDialog : public QDialog {
    Q_OBJECT

public:
    explicit PerfProfileDialog(QWidget *parent = nullptr);
    ~PerfProfileDialog() override;

private slots:
    void onToggleCapture();
    void onCopyReport();
    void onOpenFolder();
    void pollStatus();

private:
    void loadReportPreview(const QString &path);

    QComboBox      *comboDuration;
    QPushButton    *btnToggle;
    QPushButton    *btnCopy;
    QPushButton    *btnOpenDir;
    QLabel         *lblStatus;
    QLabel         *lblPath;
    QPlainTextEdit *txtPreview;
    QTimer         *pollTimer;
    QString         lastLoadedPath;
    bool            wasActive;
};

#endif /* QT_PERFPROFILEDIALOG_HPP */
