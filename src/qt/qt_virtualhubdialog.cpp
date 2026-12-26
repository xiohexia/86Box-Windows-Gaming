/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Live & Settings Virtual Hub management dialog (external
 *          86Box-hub launcher, keyed invite copy/paste, peer table,
 *          RTT, duplicate-MAC warning, Lock Room / Kick / Stop Hub).
 */
#include "qt_virtualhubdialog.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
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
    setMinimumWidth(620);

    const netcard_conf_t &nc = net_cards_conf[cardNum];
    curAdminKey              = QString::fromUtf8(nc.nrs_admin_key);

    auto *root = new QVBoxLayout(this);

    /* ---- 1. Connection / Join Group ---- */
    auto *grpConn = new QGroupBox(tr("Hub Connection (Join / Client)"), this);
    auto *connLay = new QGridLayout(grpConn);

    editHost   = new QLineEdit(QString::fromUtf8(nc.nrs_hostname), grpConn);
    editKey    = new QLineEdit(QString::fromUtf8(nc.secret), grpConn);
    editNick   = new QLineEdit(QString::fromUtf8(nc.nrs_nick[0] ? nc.nrs_nick : "Player"), grpConn);
    chkEncrypt = new QCheckBox(tr("Encrypt traffic (ChaCha20-Poly1305 AEAD)"), grpConn);

    editHost->setPlaceholderText(tr("100.x.y.z:8086 or 127.0.0.1:8086"));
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
    auto *grpHost = new QGroupBox(tr("Host Room (External 86Box-hub Process — Survives VM Reboots)"), this);
    auto *hostLay = new QGridLayout(grpHost);

    spinPort     = new QSpinBox(grpHost);
    spinMaxPeers = new QSpinBox(grpHost);
    chkDhcp      = new QCheckBox(tr("Virtual DHCP (192.168.86.10-50, private LAN, MTU 1200)"), grpHost);
    comboAdvIp   = new QComboBox(grpHost);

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

    btnStartHub = new QPushButton(tr("Launch Local Hub && Connect"), grpHost);
    btnCopyInv  = new QPushButton(tr("Copy Keyed Invite"), grpHost);
    btnLockRoom = new QPushButton(tr("Lock Room"), grpHost);
    btnKickPeer = new QPushButton(tr("Kick Selected"), grpHost);
    btnStopHub  = new QPushButton(tr("Stop Hub"), grpHost);

    btnLockRoom->setEnabled(false);
    btnKickPeer->setEnabled(false);
    btnStopHub->setEnabled(false);

    hostLay->addWidget(new QLabel(tr("Listen Port:"), grpHost), 0, 0);
    hostLay->addWidget(spinPort, 0, 1);
    hostLay->addWidget(new QLabel(tr("Max Peers:"), grpHost), 0, 2);
    hostLay->addWidget(spinMaxPeers, 0, 3);

    hostLay->addWidget(new QLabel(tr("Advertise IP / Host:"), grpHost), 1, 0);
    hostLay->addWidget(comboAdvIp, 1, 1, 1, 3);

    hostLay->addWidget(chkDhcp, 2, 0, 1, 4);

    auto *hostBtnRow = new QHBoxLayout();
    hostBtnRow->addWidget(btnStartHub);
    hostBtnRow->addWidget(btnCopyInv);
    hostBtnRow->addStretch();
    hostBtnRow->addWidget(btnLockRoom);
    hostBtnRow->addWidget(btnKickPeer);
    hostBtnRow->addWidget(btnStopHub);
    hostLay->addLayout(hostBtnRow, 3, 0, 1, 4);

    root->addWidget(grpHost);

    /* ---- 3. Live Status & Connected Peers ---- */
    auto *grpStatus = new QGroupBox(tr("Live Status && Connected Peers"), this);
    auto *statLay   = new QVBoxLayout(grpStatus);

    lblStatus = new QLabel(liveMode ? tr("Checking status...") : tr("Live peer list is available once the VM is running with Remote Switch."), grpStatus);
    lblStatus->setWordWrap(true);
    statLay->addWidget(lblStatus);

    peerTable = new QTableWidget(0, 6, grpStatus);
    peerTable->setHorizontalHeaderLabels({ tr("#"), tr("Nickname"), tr("Guest MAC"), tr("DHCP IP"), tr("RTT"), tr("Status") });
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

    connect(btnPasteInv, &QPushButton::clicked, this, &VirtualHubDialog::onPasteInvite);
    connect(btnGenKey, &QPushButton::clicked, this, &VirtualHubDialog::onGenerateKey);
    connect(btnCopyInv, &QPushButton::clicked, this, &VirtualHubDialog::onCopyInvite);
    connect(btnStartHub, &QPushButton::clicked, this, &VirtualHubDialog::onStartLocalHub);
    connect(btnApply, &QPushButton::clicked, this, &VirtualHubDialog::onApplyConnect);
    connect(btnLockRoom, &QPushButton::clicked, this, &VirtualHubDialog::onToggleLock);
    connect(btnKickPeer, &QPushButton::clicked, this, &VirtualHubDialog::onKickSelected);
    connect(btnStopHub, &QPushButton::clicked, this, &VirtualHubDialog::onStopHub);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::accept);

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
                                        tr("Invite string (86hub://v1:...):"),
                                        QLineEdit::Normal, text, &ok)
                   .trimmed();
        if (!ok || text.isEmpty())
            return;
        if (!net_hub_invite_decode(text.toUtf8().constData(), &inv)) {
            setFeedback(tr("Invalid invite string. Expected 86hub://v1:..."), true);
            return;
        }
    }

    editHost->setText(QStringLiteral("%1:%2").arg(QString::fromUtf8(inv.host)).arg(inv.port));
    editKey->setText(QString::fromUtf8(inv.key));
    chkEncrypt->setChecked((inv.flags & HUB_FLAG_ENCRYPT) != 0);
    curAdminKey.clear();
    setFeedback(tr("Invite loaded (%1:%2, %3). Click %4.")
                    .arg(QString::fromUtf8(inv.host))
                    .arg(inv.port)
                    .arg((inv.flags & HUB_FLAG_ENCRYPT) ? tr("Encrypted") : tr("Auth-only"))
                    .arg(btnApply->text()));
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

    char out[512] = "";
    if (!net_hub_invite_encode(&inv, out, sizeof(out))) {
        setFeedback(tr("Could not encode invite string."), true);
        return;
    }

    if (auto *cb = QApplication::clipboard())
        cb->setText(QString::fromLatin1(out));
    setFeedback(tr("Keyed invite copied to clipboard (%1:%2).").arg(adv).arg(inv.port));
}

void
VirtualHubDialog::onStartLocalHub()
{
    QString key = editKey->text().trimmed();
    if (key.isEmpty()) {
        onGenerateKey();
        key = editKey->text().trimmed();
    }

    char adm[64] = "";
    net_hub_generate_key(adm, sizeof(adm));
    curAdminKey = QString::fromLatin1(adm);

    const QString exeDir  = QCoreApplication::applicationDirPath();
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

    QStringList args;
    args << QStringLiteral("--port") << QString::number(spinPort->value())
         << QStringLiteral("--max-peers") << QString::number(spinMaxPeers->value())
         << QStringLiteral("--secret") << key
         << QStringLiteral("--admin-key") << curAdminKey
         << QStringLiteral("--advertise") << comboAdvIp->currentText().trimmed()
         << QStringLiteral("--quiet");
    if (chkEncrypt->isChecked())
        args << QStringLiteral("--encrypt");
    if (!chkDhcp->isChecked())
        args << QStringLiteral("--no-dhcp");

    qint64 pid = 0;
    if (!QProcess::startDetached(hubPath, args, exeDir, &pid)) {
        setFeedback(tr("Failed to launch %1 (port %2 may already be in use).").arg(hubName).arg(spinPort->value()), true);
        return;
    }

    editHost->setText(QStringLiteral("127.0.0.1:%1").arg(spinPort->value()));
    onApplyConnect();
    onCopyInvite();
    setFeedback(tr("Launched %1 (PID %2) on UDP %3, connected locally, and copied invite to clipboard.")
                    .arg(hubName)
                    .arg(pid)
                    .arg(spinPort->value()));
}

void
VirtualHubDialog::onApplyConnect()
{
    const QByteArray hp   = hostPort().toUtf8();
    const QByteArray key  = roomKey().toUtf8();
    const QByteArray adm  = curAdminKey.toUtf8();
    const QByteArray nick = nickname().toUtf8();
    const uint8_t    enc  = chkEncrypt->isChecked() ? 1u : 0u;

    net_hub_client_reconfigure(cardNum, hp.constData(), key.constData(),
                               adm.constData(), nick.constData(), enc);
    applied = true;

    if (liveMode) {
        config_save();
        setFeedback(tr("Saved to config and reconnecting to %1...").arg(hostPort()));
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
    setFeedback(tr("Sent Shutdown command to Virtual Hub."));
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
        return;
    }

    isLocked = (st.hub_flags & HUB_FLAG_LOCKED) != 0;
    QString stateStr;
    switch (st.state) {
        case HUB_STATE_CONNECTED:
            stateStr = tr("Connected to %1 | Peer #%2 | %3 | RTT %4 ms | DHCP %5 | TX %6 / RX %7%8%9")
                           .arg(QString::fromUtf8(st.remote_host))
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
            stateStr = tr("Connecting to %1...").arg(QString::fromUtf8(st.remote_host));
            break;
        case HUB_STATE_REJECTED:
            stateStr = tr("Rejected by %1: %2")
                           .arg(QString::fromUtf8(st.remote_host))
                           .arg(QString::fromUtf8(net_hub_reject_str(st.reject_reason)));
            break;
        default:
            stateStr = tr("Disconnected (configure a Hub Address or Launch Local Hub)");
            break;
    }
    lblStatus->setText(stateStr);

    const bool canAdmin = (st.state == HUB_STATE_CONNECTED && st.is_admin != 0);
    btnLockRoom->setEnabled(canAdmin);
    btnLockRoom->setText(isLocked ? tr("Unlock Room") : tr("Lock Room"));
    btnKickPeer->setEnabled(canAdmin);
    btnStopHub->setEnabled(canAdmin);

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
