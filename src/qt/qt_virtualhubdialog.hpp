#ifndef QT_VIRTUALHUBDIALOG_HPP
#define QT_VIRTUALHUBDIALOG_HPP

#include <QDialog>
#include <QString>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTimer;

class VirtualHubDialog : public QDialog {
    Q_OBJECT

public:
    explicit VirtualHubDialog(int cardNum, bool liveMode, QWidget *parent = nullptr);
    ~VirtualHubDialog() override;

    QString hostPort() const;
    QString roomKey() const;
    QString adminKey() const;
    QString nickname() const;
    QString relayUrl() const;
    QString roomIdHex() const;
    bool    encryptEnabled() const;
    bool    wasApplied() const { return applied; }

private slots:
    void onHostModeChanged(int idx);
    void onPasteInvite();
    void onGenerateKey();
    void onCopyInvite();
    void onStartLocalHub();
    void onApplyConnect();
    void onToggleLock();
    void onKickSelected();
    void onStopHub();
    void onReplugCable();
    void pollHubStatusFile();
    void refreshStatus();

private:
    void populateAdvertiseIps();
    void setFeedback(const QString &msg, bool isError = false);

    int  cardNum  = 0;
    bool liveMode = false;
    bool applied  = false;
    bool isLocked = false;

    /* Join / Connection controls */
    QLineEdit   *editHost      = nullptr;
    QLineEdit   *editKey       = nullptr;
    QLineEdit   *editNick      = nullptr;
    QCheckBox   *chkEncrypt    = nullptr;
    QPushButton *btnPasteInv   = nullptr;
    QPushButton *btnGenKey     = nullptr;
    QPushButton *btnApply      = nullptr;

    /* Local External Hub (86Box-hub) controls */
    QComboBox   *comboHostMode = nullptr;
    QSpinBox    *spinPort      = nullptr;
    QSpinBox    *spinMaxPeers   = nullptr;
    QCheckBox   *chkDhcp        = nullptr;
    QCheckBox   *chkKeepRunning = nullptr;
    QLabel      *lblAdvIp       = nullptr;
    QComboBox   *comboAdvIp    = nullptr;
    QLabel      *lblRelayUrl   = nullptr;
    QLineEdit   *editRelayUrl  = nullptr;
    QLabel      *lblNatInfo    = nullptr;
    QPushButton *btnStartHub   = nullptr;
    QPushButton *btnCopyInv    = nullptr;
    QPushButton *btnLockRoom   = nullptr;
    QPushButton *btnKickPeer   = nullptr;
    QPushButton *btnStopHub    = nullptr;

    /* Live status & peer table */
    QLabel       *lblStatus     = nullptr;
    QLabel       *lblFeedback   = nullptr;
    QPushButton  *btnReplug     = nullptr;
    QTableWidget *peerTable     = nullptr;
    QTimer       *statusTimer  = nullptr;
    QTimer       *hubFileTimer = nullptr;

    QString curAdminKey;
    QString curRoomIdHex;
    QString pendingStatusFile;
    QString lastGeneratedInvite;
    int     statusPollAttempts = 0;
};

#endif // QT_VIRTUALHUBDIALOG_HPP
