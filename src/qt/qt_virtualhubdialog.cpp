/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Live & Settings Virtual Hub management dialog:
 *          - 3 Host Modes:
 *              0: Private LAN / Tailscale (direct IP, v1 invite)
 *              1: Internet — Auto Direct (UPnP / NAT-PMP + STUN, encrypted)
 *              2: Internet — On-Demand (Auto NAT + UDP Hole-Punch + Relay, v2 invite)
 *          - One-click Paste/Copy Keyed Invite (v1 & v2), live peer table
 *            with transport path (Direct / Direct P2P / Relayed), RTT,
 *            duplicate-MAC conflict detection, Lock / Kick / Stop Hub.
 */
#include "qt_virtualhubdialog.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <cstring>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <windows.h>
#    include <iphlpapi.h>
#else
#    include <arpa/inet.h>
#    include <ifaddrs.h>
#    include <net/if.h>
#    include <netinet/in.h>
#endif

extern "C" {
#include <86box/86box.h>
#include <86box/config.h>
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/network.h>
#include <86box/net_hub.h>
}

enum {
    HOST_MODE_LAN_TS   = 0,
    HOST_MODE_AUTO_NAT = 1,
    HOST_MODE_ONDEMAND = 2
};

static QString
formatIpv4(uint32_t ip)
{
    if (ip == 0u)
        return QStringLiteral("-");
    return QStringLiteral("%1.%2.%3.%4")
        .arg((ip >> 24) & 0xffu)
        .arg((ip >> 16) & 0xffu)
        .arg((ip >> 8) & 0xffu)
        .arg(ip & 0xffu);
}

static QString
formatMac(const uint8_t mac[6])
{
    return QString::asprintf("%02X:%02X:%02X:%02X:%02X:%02X",
                             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

VirtualHubDialog::VirtualHubDialog(int cardNum, bool liveMode, QWidget *parent)
    : QDialog(parent)
    , cardNum(cardNum)
    , liveMode(liveMode)
{
    setWindowTitle(tr("Virtual Hub — Adapter %1").arg(cardNum + 1));
    setMinimumWidth(660);

    const netcard_conf_t &nc = net_cards_conf[cardNum];
    curAdminKey              = QString::fromUtf8(nc.nrs_admin_key);
    curRoomIdHex             = QString::fromUtf8(nc.nrs_room_id);

    auto *root = new QVBoxLayout(this);

    /* ---- 1. Connection / Join Group ---- */
    auto *grpConn = new QGroupBox(tr("Hub Connection (Join / Client)"), this);
    auto *connLay = new QGridLayout(grpConn);

    editHost   = new QLineEdit(QString::fromUtf8(nc.nrs_hostname), grpConn);
    editKey    = new QLineEdit(QString::fromUtf8(nc.secret), grpConn);
    editNick   = new QLineEdit(QString::fromUtf8(nc.nrs_nick[0] ? nc.nrs_nick : "Player"), grpConn);
    chkEncrypt = new QCheckBox(tr("Encrypt traffic (ChaCha20-Poly1305 AEAD)"), grpConn);

    editHost->setPlaceholderText(tr("100.x.y.z:8086, WAN IP:port, or click Paste Invite"));
    editKey->setPlaceholderText(tr("Room key (or click Paste Invite)"));
    editNick->setMaxLength(HUB_NICK_MAX - 1);
    chkEncrypt->setChecked(nc.nrs_encrypt != 0);

    btnPasteInv = new QPushButton(tr("Paste Invite"), grpConn);
    btnGenKey   = new QPushButton(tr("Generate Key"), grpConn);
    btnApply    = new QPushButton(liveMode ? tr("Connect / Apply Live") : tr("Save Settings"), grpConn);

    connLay->addWidget(new QLabel(tr("Hub Address:"), grpConn), 0, 0);
    connLay->addWidget(editHost, 0, 1);
    connLay->addWidget(btnPasteInv, 0, 2);

    connLay->addWidget(new QLabel(tr("Room Key:"), grpConn), 1, 0);
    connLay->addWidget(editKey, 1, 1);
    connLay->addWidget(btnGenKey, 1, 2);

    connLay->addWidget(new QLabel(tr("Nickname:"), grpConn), 2, 0);
    connLay->addWidget(editNick, 2, 1);
    connLay->addWidget(btnApply, 2, 2);

    connLay->addWidget(chkEncrypt, 3, 1, 1, 2);

    root->addWidget(grpConn);

    /* ---- 2. External Local Hub (86Box-hub) Launcher & Controls ---- */
    auto *grpHost = new QGroupBox(tr("Host Room (External 86Box-hub — Tray Icon && Auto-Close)"), this);
    auto *hostLay = new QGridLayout(grpHost);

    comboHostMode = new QComboBox(grpHost);
    comboHostMode->addItem(tr("Private LAN / Tailscale (Direct IP)"));
    comboHostMode->addItem(tr("Internet — Auto Direct (UPnP / NAT-PMP + STUN)"));
    comboHostMode->addItem(tr("Internet — On-Demand (Auto NAT + Hole-Punch + Relay)"));

    spinPort       = new QSpinBox(grpHost);
    spinMaxPeers   = new QSpinBox(grpHost);
    chkDhcp        = new QCheckBox(tr("Virtual DHCP (192.168.86.10-249, private LAN, MTU 1200)"), grpHost);
    chkKeepRunning = new QCheckBox(tr("Keep hub running after 86Box closes (stays in system tray)"), grpHost);
    chkKeepRunning->setChecked(false);
    lblAdvIp       = new QLabel(tr("Advertise IP / Host:"), grpHost);
    comboAdvIp   = new QComboBox(grpHost);
    lblRelayUrl  = new QLabel(tr("Relay Server URL:"), grpHost);
    editRelayUrl = new QLineEdit(QString::fromUtf8(nc.nrs_relay), grpHost);
    editRelayUrl->setPlaceholderText(tr("wss://86box-relay.<tailnet>.ts.net  or  udp://relay.example.com:8087"));
    lblNatInfo = new QLabel(QString(), grpHost);
    lblNatInfo->setWordWrap(true);
    lblNatInfo->setStyleSheet(QStringLiteral("color: #555; font-size: 11px;"));

    spinPort->setRange(1, 65535);
    spinPort->setValue(HUB_DEFAULT_PORT);
    spinMaxPeers->setRange(2, HUB_MAX_PEERS);
    spinMaxPeers->setValue(HUB_MAX_PEERS);
    chkDhcp->setChecked(true);
    comboAdvIp->setEditable(true);
    populateAdvertiseIps();

    char     parsedHost[HUB_HOST_MAX];
    uint16_t parsedPort = HUB_DEFAULT_PORT;
    net_hub_parse_hostport(nc.nrs_hostname, parsedHost, sizeof(parsedHost), &parsedPort);
    spinPort->setValue(parsedPort);

    if (nc.nrs_relay[0] != '\0')
        comboHostMode->setCurrentIndex(HOST_MODE_ONDEMAND);

    btnStartHub = new QPushButton(tr("Launch Hub && Connect"), grpHost);
    btnCopyInv  = new QPushButton(tr("Copy Keyed Invite"), grpHost);
    btnLockRoom = new QPushButton(tr("Lock Room"), grpHost);
    btnKickPeer = new QPushButton(tr("Kick Selected"), grpHost);
    btnStopHub  = new QPushButton(tr("Stop Hub"), grpHost);

    btnLockRoom->setEnabled(false);
    btnKickPeer->setEnabled(false);
    btnStopHub->setEnabled(false);

    hostLay->addWidget(new QLabel(tr("Host Mode:"), grpHost), 0, 0);
    hostLay->addWidget(comboHostMode, 0, 1, 1, 3);

    hostLay->addWidget(new QLabel(tr("Listen Port:"), grpHost), 1, 0);
    hostLay->addWidget(spinPort, 1, 1);
    hostLay->addWidget(new QLabel(tr("Max Peers:"), grpHost), 1, 2);
    hostLay->addWidget(spinMaxPeers, 1, 3);

    hostLay->addWidget(lblAdvIp, 2, 0);
    hostLay->addWidget(comboAdvIp, 2, 1, 1, 3);

    hostLay->addWidget(lblRelayUrl, 3, 0);
    hostLay->addWidget(editRelayUrl, 3, 1, 1, 3);

    hostLay->addWidget(chkDhcp, 4, 0, 1, 4);
    hostLay->addWidget(chkKeepRunning, 5, 0, 1, 4);
    hostLay->addWidget(lblNatInfo, 6, 0, 1, 4);

    auto *hostBtnRow = new QHBoxLayout();
    hostBtnRow->addWidget(btnStartHub);
    hostBtnRow->addWidget(btnCopyInv);
    hostBtnRow->addStretch();
    hostBtnRow->addWidget(btnLockRoom);
    hostBtnRow->addWidget(btnKickPeer);
    hostBtnRow->addWidget(btnStopHub);
    hostLay->addLayout(hostBtnRow, 7, 0, 1, 4);

    root->addWidget(grpHost);

    /* ---- 3. Live Status & Connected Peers ---- */
    auto *grpStatus = new QGroupBox(tr("Live Status && Connected Peers"), this);
    auto *statLay   = new QVBoxLayout(grpStatus);

    auto *statTopRow = new QHBoxLayout();
    lblStatus = new QLabel(liveMode ? tr("Checking status...") : tr("Live peer list is available once the VM is running with Remote Switch."), grpStatus);
    lblStatus->setWordWrap(true);
    btnReplug = new QPushButton(tr("Replug Cable"), grpStatus);
    btnReplug->setToolTip(tr("Briefly unplug and replug the virtual Ethernet cable (2.5 s) so Windows 2000/XP auto-renews DHCP."));
    btnReplug->setEnabled(false);
    statTopRow->addWidget(lblStatus, 1);
    statTopRow->addWidget(btnReplug);
    statLay->addLayout(statTopRow);

    peerTable = new QTableWidget(0, 6, grpStatus);
    peerTable->setHorizontalHeaderLabels({ tr("#"), tr("Nickname"), tr("Guest MAC"), tr("DHCP IP"), tr("RTT"), tr("Path / Status") });
    peerTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    peerTable->setSelectionMode(QAbstractItemView::SingleSelection);
    peerTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    peerTable->verticalHeader()->setVisible(false);
    peerTable->horizontalHeader()->setStretchLastSection(true);
    peerTable->setMinimumHeight(140);
    statLay->addWidget(peerTable);

    root->addWidget(grpStatus);

    /* Feedback + Close row */
    auto *footRow = new QHBoxLayout();
    lblFeedback   = new QLabel(QString(), this);
    lblFeedback->setWordWrap(true);
    auto *btnClose = new QPushButton(tr("Close"), this);
    footRow->addWidget(lblFeedback, 1);
    footRow->addWidget(btnClose);
    root->addLayout(footRow);

    connect(comboHostMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &VirtualHubDialog::onHostModeChanged);
    connect(btnPasteInv, &QPushButton::clicked, this, &VirtualHubDialog::onPasteInvite);
    connect(btnGenKey, &QPushButton::clicked, this, &VirtualHubDialog::onGenerateKey);
    connect(btnCopyInv, &QPushButton::clicked, this, &VirtualHubDialog::onCopyInvite);
    connect(btnStartHub, &QPushButton::clicked, this, &VirtualHubDialog::onStartLocalHub);
    connect(btnApply, &QPushButton::clicked, this, &VirtualHubDialog::onApplyConnect);
    connect(btnLockRoom, &QPushButton::clicked, this, &VirtualHubDialog::onToggleLock);
    connect(btnKickPeer, &QPushButton::clicked, this, &VirtualHubDialog::onKickSelected);
    connect(btnStopHub, &QPushButton::clicked, this, &VirtualHubDialog::onStopHub);
    connect(btnReplug, &QPushButton::clicked, this, &VirtualHubDialog::onReplugCable);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::accept);

    onHostModeChanged(comboHostMode->currentIndex());

    hubFileTimer = new QTimer(this);
    connect(hubFileTimer, &QTimer::timeout, this, &VirtualHubDialog::pollHubStatusFile);

    statusTimer = new QTimer(this);
    connect(statusTimer, &QTimer::timeout, this, &VirtualHubDialog::refreshStatus);
    if (liveMode) {
        refreshStatus();
        statusTimer->start(1000);
    }
}

VirtualHubDialog::~VirtualHubDialog() = default;

QString
VirtualHubDialog::hostPort() const
{
    return editHost->text().trimmed();
}

QString
VirtualHubDialog::roomKey() const
{
    return editKey->text().trimmed();
}

QString
VirtualHubDialog::adminKey() const
{
    return curAdminKey;
}

QString
VirtualHubDialog::nickname() const
{
    QString n = editNick->text().trimmed();
    return n.isEmpty() ? QStringLiteral("Player") : n;
}

QString
VirtualHubDialog::relayUrl() const
{
    return editRelayUrl->text().trimmed();
}

QString
VirtualHubDialog::roomIdHex() const
{
    return curRoomIdHex;
}

bool
VirtualHubDialog::encryptEnabled() const
{
    return chkEncrypt->isChecked();
}

void
VirtualHubDialog::setFeedback(const QString &msg, bool isError)
{
    lblFeedback->setStyleSheet(isError ? QStringLiteral("color: #c62828; font-weight: bold;")
                                       : QStringLiteral("color: #2e7d32;"));
    lblFeedback->setText(msg);
}

void
VirtualHubDialog::onHostModeChanged(int idx)
{
    const bool isLan    = (idx == HOST_MODE_LAN_TS);
    const bool isRelay  = (idx == HOST_MODE_ONDEMAND);
    const bool isNet    = (idx != HOST_MODE_LAN_TS);

    lblAdvIp->setVisible(isLan);
    comboAdvIp->setVisible(isLan);
    lblRelayUrl->setVisible(isRelay);
    editRelayUrl->setVisible(isRelay);

    if (isNet)
        chkEncrypt->setChecked(true);

    if (idx == HOST_MODE_LAN_TS) {
        lblNatInfo->setText(tr("LAN / Tailscale mode: advertises the selected IP directly (zero relay overhead)."));
    } else if (idx == HOST_MODE_AUTO_NAT) {
        lblNatInfo->setText(tr("Auto Direct mode: maps UDP port on your router via NAT-PMP/UPnP + discovers WAN IP via STUN (serverless, ChaCha20 encryption forced ON)."));
    } else {
        lblNatInfo->setText(tr("On-Demand mode: tries Auto NAT + simultaneous UDP hole-punching, and falls back seamlessly to end-to-end encrypted relay (works on Starlink/CGNAT; supports Tailscale Funnel wss:// or udp:// relays)."));
    }
}

void
VirtualHubDialog::populateAdvertiseIps()
{
    QStringList tailscaleIps;
    QStringList lanIps;

#ifdef _WIN32
    ULONG            sz = 16384;
    IP_ADAPTER_INFO *ai = static_cast<IP_ADAPTER_INFO *>(malloc(sz));
    if (ai && GetAdaptersInfo(ai, &sz) == ERROR_BUFFER_OVERFLOW) {
        free(ai);
        ai = static_cast<IP_ADAPTER_INFO *>(malloc(sz));
    }
    if (ai && GetAdaptersInfo(ai, &sz) == NO_ERROR) {
        for (IP_ADAPTER_INFO *a = ai; a; a = a->Next) {
            const char *ip = a->IpAddressList.IpAddress.String;
            if (!ip || strcmp(ip, "0.0.0.0") == 0 || strncmp(ip, "127.", 4) == 0 || strncmp(ip, "169.254.", 8) == 0)
                continue;
            struct in_addr in;
            if (inet_pton(AF_INET, ip, &in) == 1) {
                uint32_t h = ntohl(in.s_addr);
                QString  s = QString::fromLatin1(ip);
                if ((h & 0xffc00000u) == 0x64400000u) {
                    if (!tailscaleIps.contains(s))
                        tailscaleIps.append(s);
                } else if (!lanIps.contains(s)) {
                    lanIps.append(s);
                }
            }
        }
    }
    free(ai);
#else
    struct ifaddrs *ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *ifp = ifs; ifp; ifp = ifp->ifa_next) {
            if (!ifp->ifa_addr || ifp->ifa_addr->sa_family != AF_INET || !(ifp->ifa_flags & IFF_UP))
                continue;
            const auto *sin = reinterpret_cast<const struct sockaddr_in *>(ifp->ifa_addr);
            uint32_t    h   = ntohl(sin->sin_addr.s_addr);
            if ((h >> 24) == 127u || (h >> 16) == 0xa9feu)
                continue;
            char buf[64];
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                QString s = QString::fromLatin1(buf);
                if ((h & 0xffc00000u) == 0x64400000u) {
                    if (!tailscaleIps.contains(s))
                        tailscaleIps.append(s);
                } else if (!lanIps.contains(s)) {
                    lanIps.append(s);
                }
            }
        }
        freeifaddrs(ifs);
    }
#endif

    for (const auto &ip : tailscaleIps)
        comboAdvIp->addItem(ip);
    for (const auto &ip : lanIps)
        comboAdvIp->addItem(ip);
    comboAdvIp->addItem(QStringLiteral("127.0.0.1"));
}

void
VirtualHubDialog::onPasteInvite()
{
    QString text;
    if (auto *cb = QApplication::clipboard())
        text = cb->text().trimmed();

    hub_invite_t inv;
    if (!text.startsWith(QStringLiteral("86hub://")) || !net_hub_invite_decode(text.toUtf8().constData(), &inv)) {
        bool ok = false;
        text    = QInputDialog::getText(this, tr("Paste Virtual Hub Invite"),
                                        tr("Invite string (86hub://v1:... or 86hub://v2:...):"),
                                        QLineEdit::Normal, text, &ok)
                   .trimmed();
        if (!ok || text.isEmpty())
            return;
        if (!net_hub_invite_decode(text.toUtf8().constData(), &inv)) {
            setFeedback(tr("Invalid invite string. Expected 86hub://v1:... or 86hub://v2:..."), true);
            return;
        }
    }

    if (inv.host[0] != '\0')
        editHost->setText(QStringLiteral("%1:%2").arg(QString::fromUtf8(inv.host)).arg(inv.port));
    else
        editHost->clear();

    editKey->setText(QString::fromUtf8(inv.key));
    chkEncrypt->setChecked((inv.flags & HUB_FLAG_ENCRYPT) != 0);
    curAdminKey.clear();

    if (inv.version == HUB_INVITE_V2 && inv.relay[0] != '\0') {
        char rid_hex[HUB_ROOM_ID_LEN * 2 + 1];
        net_hub_room_id_to_hex(inv.room_id, rid_hex);
        curRoomIdHex = QString::fromLatin1(rid_hex);
        editRelayUrl->setText(QString::fromUtf8(inv.relay));
        setFeedback(tr("On-Demand v2 invite loaded (Relay %1, %2). Click %3.")
                        .arg(QString::fromUtf8(inv.relay))
                        .arg((inv.flags & HUB_FLAG_ENCRYPT) ? tr("Encrypted") : tr("Auth-only"))
                        .arg(btnApply->text()));
    } else {
        curRoomIdHex.clear();
        editRelayUrl->clear();
        setFeedback(tr("Invite loaded (%1:%2, %3). Click %4.")
                        .arg(QString::fromUtf8(inv.host))
                        .arg(inv.port)
                        .arg((inv.flags & HUB_FLAG_ENCRYPT) ? tr("Encrypted") : tr("Auth-only"))
                        .arg(btnApply->text()));
    }
}

void
VirtualHubDialog::onGenerateKey()
{
    char key[64] = "";
    if (net_hub_generate_key(key, sizeof(key))) {
        editKey->setText(QString::fromLatin1(key));
        setFeedback(tr("Generated new 128-bit room key."));
    }
}

void
VirtualHubDialog::onCopyInvite()
{
    const int mode = comboHostMode->currentIndex();
    if (mode != HOST_MODE_LAN_TS) {
        /* If dialog was reopened while hub is still running, recover active invite from status file */
        if (lastGeneratedInvite.isEmpty()) {
            const QString sfPath = QDir::temp().filePath(
                QStringLiteral("86box_hub_status_%1.txt").arg(spinPort->value()));
            QFile f(sfPath);
            if (f.exists() && f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                QTextStream in(&f);
                while (!in.atEnd()) {
                    const QString line = in.readLine();
                    if (line.startsWith(QLatin1String("invite="))) {
                        lastGeneratedInvite = line.mid(7).trimmed();
                        break;
                    }
                }
                f.close();
            }
        }
        if (!lastGeneratedInvite.isEmpty()) {
            if (auto *cb = QApplication::clipboard())
                cb->setText(lastGeneratedInvite);
            setFeedback(tr("Copied active invite string to clipboard."));
            return;
        }
        setFeedback(tr("Click Launch Hub & Connect first so NAT/STUN discovery can build the internet invite."), true);
        return;
    }

    QString adv = comboAdvIp->currentText().trimmed();
    QString key = editKey->text().trimmed();
    if (adv.isEmpty()) {
        setFeedback(tr("Enter an Advertise IP or hostname first."), true);
        return;
    }
    if (key.isEmpty()) {
        onGenerateKey();
        key = editKey->text().trimmed();
    }

    hub_invite_t inv;
    memset(&inv, 0, sizeof(inv));
    snprintf(inv.host, sizeof(inv.host), "%s", adv.toUtf8().constData());
    inv.port  = static_cast<uint16_t>(spinPort->value());
    inv.flags = static_cast<uint8_t>((chkEncrypt->isChecked() ? HUB_FLAG_ENCRYPT : 0u)
                                     | (chkDhcp->isChecked() ? HUB_FLAG_DHCP : 0u));
    snprintf(inv.key, sizeof(inv.key), "%s", key.toUtf8().constData());

    char out[640] = "";
    if (!net_hub_invite_encode(&inv, out, sizeof(out))) {
        setFeedback(tr("Could not encode invite string."), true);
        return;
    }

    if (auto *cb = QApplication::clipboard())
        cb->setText(QString::fromLatin1(out));
    setFeedback(tr("Keyed invite copied to clipboard."));
}

void
VirtualHubDialog::onStartLocalHub()
{
    const int mode = comboHostMode->currentIndex();
    if (mode == HOST_MODE_ONDEMAND && editRelayUrl->text().trimmed().isEmpty()) {
        setFeedback(tr("Please enter a Relay Server URL (e.g. wss://your-relay.ts.net or udp://host:8087)."), true);
        return;
    }

    /* If we are already connected as Admin to an existing local hub, shut it down cleanly
       first so it releases the UDP port (and router UPnP/NAT-PMP mapping) before relaunch! */
    if (liveMode) {
        hub_client_status_t st;
        if (net_hub_client_get_status(cardNum, &st) && st.state == HUB_STATE_CONNECTED && st.is_admin != 0) {
            net_hub_client_send_admin(cardNum, HUB_ADMIN_SHUTDOWN, 0);
            QThread::msleep(250);
        }
    }

    QString key = editKey->text().trimmed();
    if (key.isEmpty()) {
        onGenerateKey();
        key = editKey->text().trimmed();
    }

    char adm[64] = "";
    net_hub_generate_key(adm, sizeof(adm));
    curAdminKey = QString::fromLatin1(adm);

    if (mode != HOST_MODE_LAN_TS)
        chkEncrypt->setChecked(true);

    const QString exeDir = QCoreApplication::applicationDirPath();
#ifdef _WIN32
    const QString hubName = QStringLiteral("86Box-hub.exe");
#else
    const QString hubName = QStringLiteral("86Box-hub");
#endif
    const QString hubPath = QDir(exeDir).filePath(hubName);
    if (!QFileInfo::exists(hubPath)) {
        setFeedback(tr("Could not find %1 next to 86Box.").arg(hubPath), true);
        return;
    }

    lastGeneratedInvite.clear();
    pendingStatusFile = QDir::temp().filePath(
        QStringLiteral("86box_hub_status_%1.txt").arg(spinPort->value()));
    QFile::remove(pendingStatusFile);

    QStringList args;
    args << QStringLiteral("--port") << QString::number(spinPort->value())
         << QStringLiteral("--max-peers") << QString::number(spinMaxPeers->value())
         << QStringLiteral("--secret") << key
         << QStringLiteral("--admin-key") << curAdminKey
         << QStringLiteral("--status-file") << pendingStatusFile
         << QStringLiteral("--tray")
         << QStringLiteral("--quiet");

    if (!chkKeepRunning->isChecked())
        args << QStringLiteral("--owner-pid") << QString::number(QCoreApplication::applicationPid());

    if (mode == HOST_MODE_LAN_TS) {
        args << QStringLiteral("--advertise") << comboAdvIp->currentText().trimmed();
        curRoomIdHex.clear();
    } else if (mode == HOST_MODE_AUTO_NAT) {
        args << QStringLiteral("--auto-nat");
        curRoomIdHex.clear();
    } else {
        uint8_t rid[HUB_ROOM_ID_LEN];
        char    rhex[HUB_ROOM_ID_LEN * 2 + 1];
        net_hub_random_bytes(rid, sizeof(rid));
        net_hub_room_id_to_hex(rid, rhex);
        curRoomIdHex = QString::fromLatin1(rhex);
        args << QStringLiteral("--auto-nat")
             << QStringLiteral("--relay-url") << editRelayUrl->text().trimmed()
             << QStringLiteral("--room-id") << curRoomIdHex;
    }

    if (chkEncrypt->isChecked())
        args << QStringLiteral("--encrypt");
    if (!chkDhcp->isChecked())
        args << QStringLiteral("--no-dhcp");

    qint64 pid = 0;
    if (!QProcess::startDetached(hubPath, args, exeDir, &pid)) {
        setFeedback(tr("Failed to launch %1 (port %2 may already be in use).").arg(hubName).arg(spinPort->value()), true);
        return;
    }

    /* Host VM always connects to its own local hub via loopback 127.0.0.1 (zero relay lag for host!) */
    editHost->setText(QStringLiteral("127.0.0.1:%1").arg(spinPort->value()));
    {
        const QByteArray hp   = hostPort().toUtf8();
        const QByteArray rkey = roomKey().toUtf8();
        const QByteArray akey = curAdminKey.toUtf8();
        const QByteArray nick = nickname().toUtf8();
        const uint8_t    enc  = chkEncrypt->isChecked() ? 1u : 0u;
        /* Host connects locally on 127.0.0.1, but persist relay URL in config for convenience */
        net_hub_client_reconfigure_ex(cardNum, hp.constData(), rkey.constData(),
                                      akey.constData(), nick.constData(), enc, "", "");
        if (mode == HOST_MODE_ONDEMAND) {
            snprintf(net_cards_conf[cardNum].nrs_relay, sizeof(net_cards_conf[cardNum].nrs_relay),
                     "%s", editRelayUrl->text().trimmed().toUtf8().constData());
        }
        applied = true;
        if (liveMode) {
            config_save();
            refreshStatus();
        }
    }

    if (mode == HOST_MODE_LAN_TS) {
        onCopyInvite();
        setFeedback(tr("Launched %1 (PID %2) on UDP %3, connected locally, and copied invite.")
                        .arg(hubName)
                        .arg(pid)
                        .arg(spinPort->value()));
    } else {
        statusPollAttempts = 0;
        hubFileTimer->start(250);
        setFeedback(tr("Launched %1 (PID %2) — running NAT discovery%3 and generating invite...")
                        .arg(hubName)
                        .arg(pid)
                        .arg(mode == HOST_MODE_ONDEMAND ? tr(" + relay registration") : QString()));
    }
}

void
VirtualHubDialog::pollHubStatusFile()
{
    statusPollAttempts++;
    QFile f(pendingStatusFile);
    if (!f.exists() || !f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (statusPollAttempts > 40) {
            hubFileTimer->stop();
            setFeedback(tr("Hub launched, but NAT/relay status timed out. You can still Copy Keyed Invite."), true);
        }
        return;
    }

    QString errStr;
    QString invite;
    QString natStr;
    QString rlyStr;
    bool    rlyReady = false;

    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString line = in.readLine();
        const int     eq   = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString k = line.left(eq).trimmed();
        const QString v = line.mid(eq + 1).trimmed();
        if (k == QLatin1String("error"))
            errStr = v;
        else if (k == QLatin1String("invite"))
            invite = v;
        else if (k == QLatin1String("nat"))
            natStr = v;
        else if (k == QLatin1String("relay"))
            rlyStr = v;
        else if (k == QLatin1String("relay_ready"))
            rlyReady = (v == QLatin1String("1"));
    }
    f.close();

    if (!errStr.isEmpty()) {
        hubFileTimer->stop();
        setFeedback(tr("Hub failed to start: %1 (stop any running 86Box-hub on port %2 or choose another port).")
                        .arg(errStr)
                        .arg(spinPort->value()),
                    true);
        return;
    }

    if (invite.isEmpty())
        return;

    lastGeneratedInvite = invite;
    if (auto *cb = QApplication::clipboard())
        cb->setText(invite);

    QString info = tr("NAT: %1").arg(natStr.isEmpty() ? tr("Direct") : natStr);
    if (!rlyStr.isEmpty())
        info += tr(" | Relay: %1 (%2)").arg(rlyStr, rlyReady ? tr("registered") : tr("connecting..."));
    lblNatInfo->setText(info);

    setFeedback(tr("Hub ready! Keyed invite copied to clipboard (%1).").arg(natStr));
    if (rlyStr.isEmpty() || rlyReady || statusPollAttempts > 30)
        hubFileTimer->stop();
}

void
VirtualHubDialog::onApplyConnect()
{
    const QByteArray hp   = hostPort().toUtf8();
    const QByteArray key  = roomKey().toUtf8();
    const QByteArray adm  = curAdminKey.toUtf8();
    const QByteArray nick = nickname().toUtf8();
    const QByteArray rurl = relayUrl().toUtf8();
    const QByteArray rid  = curRoomIdHex.toUtf8();
    const uint8_t    enc  = chkEncrypt->isChecked() ? 1u : 0u;

    /* Only pass relay URL to client if we actually have a room_id (from a v2 invite) */
    const char *use_rurl = (rid.size() >= static_cast<int>(HUB_ROOM_ID_LEN * 2)) ? rurl.constData() : "";
    const char *use_rid  = (rid.size() >= static_cast<int>(HUB_ROOM_ID_LEN * 2)) ? rid.constData() : "";

    net_hub_client_reconfigure_ex(cardNum, hp.constData(), key.constData(),
                                  adm.constData(), nick.constData(), enc,
                                  use_rurl, use_rid);
    applied = true;

    if (liveMode) {
        config_save();
        setFeedback(tr("Saved to config and reconnecting%1...")
                        .arg(use_rurl[0] ? tr(" (Direct + Hole-Punch/Relay)") : QStringLiteral(" to ") + hostPort()));
        refreshStatus();
    } else {
        setFeedback(tr("Updated Remote Switch settings (will save when you click OK)."));
    }
}

void
VirtualHubDialog::onToggleLock()
{
    net_hub_client_send_admin(cardNum, isLocked ? HUB_ADMIN_UNLOCK : HUB_ADMIN_LOCK, 0);
    setFeedback(isLocked ? tr("Sent Unlock Room command...") : tr("Sent Lock Room command..."));
}

void
VirtualHubDialog::onKickSelected()
{
    int row = peerTable->currentRow();
    if (row < 0)
        return;
    auto *item = peerTable->item(row, 0);
    if (!item)
        return;
    uint8_t pid = static_cast<uint8_t>(item->data(Qt::UserRole).toUInt());
    if (pid == 0u)
        return;
    net_hub_client_send_admin(cardNum, HUB_ADMIN_KICK, pid);
    setFeedback(tr("Sent Kick command for peer #%1.").arg(pid));
}

void
VirtualHubDialog::onStopHub()
{
    net_hub_client_send_admin(cardNum, HUB_ADMIN_SHUTDOWN, 0);
    lastGeneratedInvite.clear();
    setFeedback(tr("Sent Shutdown command to Virtual Hub (router port mapping will close cleanly)."));
}

void
VirtualHubDialog::onReplugCable()
{
    if (net_hub_client_replug_cable(cardNum))
        setFeedback(tr("Unplugging virtual Ethernet cable for 2.5 s to trigger guest DHCP renewal..."));
    else
        setFeedback(tr("Remote Switch client is not active."), true);
}

void
VirtualHubDialog::refreshStatus()
{
    hub_client_status_t st;
    if (!net_hub_client_get_status(cardNum, &st)) {
        lblStatus->setText(tr("Remote Switch client is not active on Adapter %1.").arg(cardNum + 1));
        peerTable->setRowCount(0);
        btnLockRoom->setEnabled(false);
        btnKickPeer->setEnabled(false);
        btnStopHub->setEnabled(false);
        btnReplug->setEnabled(false);
        return;
    }

    isLocked = (st.hub_flags & HUB_FLAG_LOCKED) != 0;
    QString xportStr;
    if (st.transport_mode == HUB_XPORT_RELAYED)
        xportStr = tr("Relayed (Encrypted)");
    else if (st.transport_mode == HUB_XPORT_P2P_PUNCHED)
        xportStr = tr("Direct P2P (Hole-Punched)");
    else
        xportStr = tr("Direct");

    QString targetStr = st.remote_host[0] ? QString::fromUtf8(st.remote_host) : QString::fromUtf8(st.relay_url);
    QString stateStr;
    switch (st.state) {
        case HUB_STATE_CONNECTED:
            stateStr = tr("Connected (%1) | Peer #%2 | %3 | RTT %4 ms | DHCP %5 | TX %6 / RX %7%8%9")
                           .arg(xportStr)
                           .arg(st.self_peer_id)
                           .arg((st.hub_flags & HUB_FLAG_ENCRYPT) ? tr("Encrypted") : tr("Auth-only"))
                           .arg(st.self_rtt_ms)
                           .arg(formatIpv4(st.self_dhcp_ip))
                           .arg(st.tx_frames)
                           .arg(st.rx_frames)
                           .arg(st.is_admin ? tr(" | ADMIN") : QString())
                           .arg(isLocked ? tr(" | LOCKED") : QString());
            break;
        case HUB_STATE_CONNECTING:
            stateStr = tr("Connecting to %1%2...")
                           .arg(targetStr)
                           .arg(st.relay_url[0] ? tr(" (trying Direct + Hole-Punch + Relay)") : QString());
            break;
        case HUB_STATE_REJECTED:
            stateStr = tr("Rejected by %1: %2")
                           .arg(targetStr)
                           .arg(QString::fromUtf8(net_hub_reject_str(st.reject_reason)));
            break;
        default:
            stateStr = tr("Disconnected (Paste Invite or Launch Hub)");
            break;
    }
    lblStatus->setText(stateStr);

    const bool canAdmin = (st.state == HUB_STATE_CONNECTED && st.is_admin != 0);
    btnLockRoom->setEnabled(canAdmin);
    btnLockRoom->setText(isLocked ? tr("Unlock Room") : tr("Lock Room"));
    btnKickPeer->setEnabled(canAdmin);
    btnStopHub->setEnabled(canAdmin);
    btnReplug->setEnabled(st.state == HUB_STATE_CONNECTED);

    peerTable->setRowCount(st.peer_count);
    for (int i = 0; i < st.peer_count; i++) {
        const hub_peer_status_t &p = st.peers[i];

        auto *idItem = new QTableWidgetItem(QString::number(p.peer_id));
        idItem->setData(Qt::UserRole, static_cast<unsigned int>(p.peer_id));

        QStringList tags;
        if (p.flags & HUB_PEER_SELF)
            tags << tr("You");
        if (p.flags & HUB_PEER_ADMIN)
            tags << tr("Host");
        if (p.flags & HUB_PEER_RELAYED)
            tags << tr("Relayed");
        else if (p.flags & HUB_PEER_P2P_PUNCHED)
            tags << tr("Direct P2P");
        else
            tags << tr("Direct");
        if (p.flags & HUB_PEER_MAC_CONFLICT)
            tags << tr("MAC CONFLICT! Regenerate MAC");

        peerTable->setItem(i, 0, idItem);
        peerTable->setItem(i, 1, new QTableWidgetItem(QString::fromUtf8(p.nick)));
        peerTable->setItem(i, 2, new QTableWidgetItem(formatMac(p.mac)));
        peerTable->setItem(i, 3, new QTableWidgetItem(formatIpv4(p.dhcp_ip)));
        peerTable->setItem(i, 4, new QTableWidgetItem(QStringLiteral("%1 ms").arg(p.rtt_ms)));
        peerTable->setItem(i, 5, new QTableWidgetItem(tags.join(QStringLiteral(", "))));

        if (p.flags & HUB_PEER_MAC_CONFLICT) {
            for (int col = 0; col < 6; col++) {
                if (auto *it = peerTable->item(i, col))
                    it->setForeground(QBrush(QColor(0xc6, 0x28, 0x28)));
            }
        }
    }
    peerTable->resizeColumnsToContents();
}
