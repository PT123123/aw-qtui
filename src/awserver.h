// awserver.h —— 本地 aw-server 服务端管理：定位/探测/拉起/看护/自启
#pragma once

#include <QObject>
#include <QString>

class QTimer;

namespace awqtui {

// 本地服务端默认端口 / 局域网监听地址（多机互通，Syncthing 式）
constexpr quint16 kServerPort = 5600;
// 局域网设备发现（UDP 广播）端口：aw-sync-rust 固定 46000
constexpr quint16 kServerDiscoveryPort = 46000;
constexpr const char *kServerListenHost = "0.0.0.0";   // 监听所有网卡（局域网多机互通）
constexpr const char *kServerProbeHost = "127.0.0.1";  // 探测始终用回环（0.0.0.0 监听时回环可连）
constexpr const char *kServerFirewallRule = "aw-qtui-server";         // 惯用防火墙规则名（TCP 5600，手动添加时对齐它便于检测）
constexpr const char *kServerFirewallRuleUdp = "aw-qtui-server-udp";  // 惯用防火墙规则名（UDP 46000 发现）

// 本地服务端管理（sidecar）。
// 客户端通过相对路径定位打包的 aw-server.exe，端口探测确认未运行则拉起，
// 并周期性看护：若探测失败则重新拉起，保证采集/读写连续性。
class ServerLauncher : public QObject
{
    Q_OBJECT
public:
    explicit ServerLauncher(QObject *parent = nullptr);
    ~ServerLauncher() override;

    // 定位打包的服务端 exe（优先 <appDir>/server/aw-server.exe，其次 <appDir>/aw-server.exe）。
    // 未找到返回空串。
    static QString locateServerExe();

    // 端口探测：host:port 是否已在监听（同步，阻塞至多 timeoutMs 毫秒）。
    static bool probePort(const QString &host, quint16 port, int timeoutMs = 600);

    // 默认服务端数据目录：%APPDATA%\aw-qtui\aw-qtui\server（与客户端 ini 同一根）
    static QString defaultServerDataDir();

    // 拉起本地 server（独立进程，工作目录=数据目录）。已监听则不重复拉起。
    // Windows 上以 CREATE_NO_WINDOW 派生，不会弹出控制台窗口。
    // 返回 true 表示已确保 server 在运行（要么已在、要么启动下发成功）。
    bool ensureServerRunning(const QString &host, quint16 port, const QString &dataDir);

    // 开启/关闭看护轮询：每 intervalMs 探测一次，异常退出则重新拉起。
    void setWatch(bool on, const QString &host, quint16 port, const QString &dataDir,
                  int intervalMs = 15000);
    bool watchEnabled() const { return m_watch; }

    // 自启：注册/移除 HKCU Run 项（当前用户登录自启，无需 admin）。
    // 注册的不是 aw-server.exe 本身（console 程序登录时会弹控制台窗口），而是本 exe
    // 的 --spawn-server 旁路：由无控制台的 GUI 进程以 CREATE_NO_WINDOW 派生服务端。
    static bool installAutostart(const QString &serverExe, const QString &dataDir, quint16 port);
    static bool uninstallAutostart();
    static bool autostartInstalled();

    // --spawn-server 自启旁路（main() 在构造 QApplication 之前调用）。
    // 不是该模式返回 -1；是则完成派生并以返回值作为进程退出码。
    static int spawnServerIfBootstrapMode();

    // 防火墙（与 LocalSend 同策略）：程序**不代写规则、不提权**，入站放行交给
    // Windows 首次监听时的「允许访问」弹窗（普通权限，点一次允许即建规则），
    // 或用户手动放行。这里只做被动检测（纯读，无需 admin）：两条命名规则
    // （TCP 5600 / UDP 46000）是否都在，供启动日志提示与排错。
    static bool firewallRuleExists();

signals:
    // server 运行状态变化（看护轮询探测到后发出）
    void serverStateChanged(bool running);

private slots:
    void onWatchTick();

private:
    // 端口已被「同族旧版本」服务端占用时：结束它并等待端口释放。
    // 返回 true = 旧的已让位、端口空出（可立刻拉起当前版）；false = 仍是当前版/替换失败（保持现状）。
    bool replaceStaleServer(quint16 port);
    // 查询进程可执行文件绝对路径（只读、低权限探查）。
    static QString processExePath(quint32 pid);

    QString m_host;
    quint16 m_port = 0;
    QString m_dataDir;
    bool m_watch = false;
    bool m_lastRunning = false;
    QTimer *m_timer;
};

} // namespace awqtui
