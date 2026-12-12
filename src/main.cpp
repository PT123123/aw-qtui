// main.cpp —— 入口：python 之外完全独立运行的 C++ Qt 客户端
#include "apiclient.h"
#include "appsettings.h"
#include "autostart.h"
#include "awserver.h"
#include "config.h"
#include "mainwindow.h"
#include "settingsdialog.h"
#include "singleinstance.h"
#include "theme.h"

#include <QApplication>
#include <QColor>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <QStringList>
#include <exception>
#include <new>

// 崩溃诊断：SEH 未处理异常（如访问违例 0xC0000005）走这里落盘 minidump + 异常上下文，
// 便于定位 Qt 层 use-after-free / 内存破坏。产物在 %TEMP%\awqtui_crash\ 下。
#include <windows.h>
#include <shobjidl.h>  // SetCurrentProcessExplicitAppUserModelID
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

static LONG WINAPI CrashHandler(EXCEPTION_POINTERS *ep)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    const QString stamp = QStringLiteral("%1%2%3_%4%5%6")
                              .arg(st.wYear, 4, 10, QLatin1Char('0'))
                              .arg(st.wMonth, 2, 10, QLatin1Char('0'))
                              .arg(st.wDay, 2, 10, QLatin1Char('0'))
                              .arg(st.wHour, 2, 10, QLatin1Char('0'))
                              .arg(st.wMinute, 2, 10, QLatin1Char('0'))
                              .arg(st.wSecond, 2, 10, QLatin1Char('0'));
    const QString dir = QDir::tempPath() + QStringLiteral("/awqtui_crash");
    QDir().mkpath(dir);

    // 1) 异常上下文日志
    {
        const QString logPath = dir + QStringLiteral("/crash_%1.log").arg(stamp);
        QFile f(logPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream out(&f);
            out << "exception=0x" << QString::number(ep->ExceptionRecord->ExceptionCode, 16)
                << " address=0x" << QString::number(reinterpret_cast<quintptr>(ep->ExceptionRecord->ExceptionAddress), 16)
                << "\n";
            if (ep->ContextRecord) {
                const auto *c = ep->ContextRecord;
                out << "rip=0x" << QString::number(c->Rip, 16)
                    << " rsp=0x" << QString::number(c->Rsp, 16)
                    << " rbp=0x" << QString::number(c->Rbp, 16)
                    << " rax=0x" << QString::number(c->Rax, 16)
                    << " rbx=0x" << QString::number(c->Rbx, 16)
                    << " rcx=0x" << QString::number(c->Rcx, 16)
                    << " rdx=0x" << QString::number(c->Rdx, 16)
                    << " rsi=0x" << QString::number(c->Rsi, 16)
                    << " rdi=0x" << QString::number(c->Rdi, 16)
                    << "\n";
                // 返回地址栈（调用栈回溯，供无符号快速定位）
                const quintptr *p = reinterpret_cast<const quintptr *>(c->Rsp);
                for (int i = 0; i < 32; ++i) {
                    quintptr val;
                    if (!IsBadReadPtr(p, sizeof(quintptr))) {
                        val = *p;
                        out << "rsp[" << i << "]=0x" << QString::number(val, 16) << "\n";
                    }
                    ++p;
                }
            }
            out.flush();
        }
    }
    // 2) 完整 minidump
    {
        const QString dmpPath = dir + QStringLiteral("/crash_%1.dmp").arg(stamp);
        const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(dmpPath.utf16()), GENERIC_WRITE, 0,
                                     nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei{};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = ep;
            mei.ClientPointers = FALSE;
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h,
                              MiniDumpWithFullMemory, &mei, nullptr, nullptr);
            CloseHandle(h);
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

using namespace awqtui;

// 调试日志：把 qDebug 输出重定向到 %TEMP%\awqtui_debug.log
static void debugMessageHandler(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    static QFile logFile(QDir::tempPath() + QStringLiteral("/awqtui_debug.log"));
    static bool initialized = false;
    if (!initialized) {
        logFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text);
        initialized = true;
    }
    QTextStream out(&logFile);
    const char *typeStr = "DEBUG";
    switch (type) {
    case QtWarningMsg: typeStr = "WARN"; break;
    case QtCriticalMsg: typeStr = "CRIT"; break;
    case QtFatalMsg: typeStr = "FATAL"; break;
    default: break;
    }
    out << QStringLiteral("[%1] %2: %3\n").arg(typeStr).arg(ctx.function ? ctx.function : "?").arg(msg);
    out.flush();
    logFile.flush();   // 必须落到磁盘：崩溃诊断时进程不会析构，只靠 QTextStream 缓冲会丢掉最后几条
}

int main(int argc, char *argv[])
{
    qInstallMessageHandler(debugMessageHandler);
    SetUnhandledExceptionFilter(&CrashHandler);
    qDebug() << "=== awqtui starting ===";

    // Win11 任务栏分组键：必须早于任何窗口显示设置。
    // 本项目 exe 不内嵌 .ico 资源，未设 ID 时任务栏会 fallback 到 exe 内嵌图标 → 显示默认通用图标；
    // 托盘图标走 QSystemTrayIcon::setIcon 运行时绘制，不受此影响，故此前任务栏与托盘图标不一致。
    SetCurrentProcessExplicitAppUserModelID(L"aw-qtui.App");

    // HKCU Run 的 aw-qtui-server 项以 `awqtui.exe --spawn-server ...` 调起本进程：
    // GUI exe 没有控制台，在这里（QApplication 之前）派生出 server 后立即退出，
    // 避免登录时弹一个 aw-server 控制台窗口。非该模式返回 -1，继续正常启动。
    {
        const int spawnRc = ServerLauncher::spawnServerIfBootstrapMode();
        if (spawnRc >= 0)
            return spawnRc;
    }

    QApplication app(argc, argv);
    qDebug() << "QApplication created";
    QApplication::setApplicationName(QStringLiteral("aw-qtui"));
    QApplication::setApplicationVersion(kAppVersion);
    QApplication::setOrganizationName(QStringLiteral("aw-qtui"));
    // 常驻托盘的应用：主窗口隐藏到托盘后，关掉最后一个浮窗（如快速记录窗）不应退出进程
    QApplication::setQuitOnLastWindowClosed(false);

    // 单实例仲裁移到 parser 之后：截图 / 提权辅助模式不参与仲裁（见下方 acquire 调用）。
    // 语义与规则见 src/singleinstance.h —— 旧版让位给新版，同版本唤起已有窗口。

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("aw-qtui — ActivityWatch 收件箱 / 局域网同步桌面客户端（对齐 aw-inbox / aw-server-rust 协议）"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption urlOpt(QStringLiteral("url"), QStringLiteral("服务端地址（默认 %1）").arg(kDefaultServerUrl),
                              QStringLiteral("url"));
    parser.addOption(urlOpt);
    QCommandLineOption shotOpt(QStringLiteral("screenshot"),
                               QStringLiteral("启动后把两页截图存到目录并退出（测试用）"),
                               QStringLiteral("dir"));
    parser.addOption(shotOpt);
    QCommandLineOption shotDelayOpt(QStringLiteral("shot-delay"),
                                    QStringLiteral("截图前等待毫秒数（默认 1200，配合 --screenshot）"),
                                    QStringLiteral("ms"), QStringLiteral("1200"));
    parser.addOption(shotDelayOpt);
    QCommandLineOption shotSettingsOpt(QStringLiteral("shot-settings"),
                                       QStringLiteral("打开设置对话框并截图后退出（测试用）"),
                                       QStringLiteral("dir"));
    parser.addOption(shotSettingsOpt);
    QCommandLineOption emitIconOpt(QStringLiteral("emit-icon"),
                                   QStringLiteral("把程序图标导出为各尺寸 PNG 后退出（构建 app.ico 用，见 just icon）"),
                                   QStringLiteral("dir"));
    parser.addOption(emitIconOpt);
    QCommandLineOption iconVariantOpt(
        QStringLiteral("icon-variant"),
        QStringLiteral("配合 --emit-icon 使用：指定图标变体 id（green/teal/blue），缺省读当前设置"),
        QStringLiteral("id"));
    parser.addOption(iconVariantOpt);
    QCommandLineOption hiddenOpt(
        QStringLiteral("hidden"),
        QStringLiteral("启动后不显示主窗口，仅驻留系统托盘（开机自启用，见注册表 Run 项 aw-qtui）"));
    parser.addOption(hiddenOpt);
    parser.process(app);

    // 图标导出：纯离屏渲染，不建窗口、不参与单实例仲裁
    const QString emitIconDir = parser.value(emitIconOpt);
    if (!emitIconDir.isEmpty()) {
        // 内嵌进 exe 的图标必须与用户当前选中的变体同色，否则任务管理器 / 资源管理器里
        // 显示的仍是默认款，跟窗口、托盘上的图标对不上。这里在 gAppIcon 由设置赋值
        // （见下方启动流程）之前就返回了，所以要自己赋一次。
        const QString vid = parser.value(iconVariantOpt);
        gAppIcon = findAppIcon(vid.isEmpty() ? loadAppIconId() : vid);
        qInfo().noquote() << "[emit-icon] variant =" << QString::fromLatin1(gAppIcon->id)
                          << QString::fromLatin1(gAppIcon->stroke);
        QDir().mkpath(emitIconDir);
        int written = 0;
        for (const int px : {16, 24, 32, 48, 64, 128, 256}) {
            const QString out = emitIconDir + QStringLiteral("/icon_%1.png").arg(px);
            // 全端统一实心折页款，导出的 PNG 直接合成 exe 内嵌 app.ico
            if (renderAppIconPixmap(px, nullptr, true).save(out, "PNG"))
                ++written;
            else
                qWarning() << "[emit-icon] write failed:" << out;
        }
        qInfo() << "[emit-icon]" << written << "PNG written to" << emitIconDir;
        return written == 7 ? 0 : 1;
    }

    // ── 跨版本单实例仲裁（必须在 exec 之前，会阻塞等旧实例退出）──
    // 规则：持锁者更旧 → 请求它优雅让位后本实例接管；同版本 → 唤起已有窗口且本实例退出；
    //       持锁者更新 → 本实例静默退出（不降级抢位）。细节见 src/singleinstance.h。
    awqtui::SingleInstance instanceGuard;
    // 截图 / 提权辅助模式跑完即退，既不参与仲裁也不抢锁
    const bool arbitrate = parser.value(shotOpt).isEmpty() && parser.value(shotSettingsOpt).isEmpty();
    const awqtui::SingleInstance::Role role = instanceGuard.acquire(arbitrate);
    if (role != awqtui::SingleInstance::Role::Primary) {
        const QString detail = instanceGuard.lastDetail();
        qWarning().noquote() << "[single]" << detail;
        // 双击启动（无控制台）时给一个明确提示；被脚本拉起时只留日志，不阻塞自动化
        if (role == awqtui::SingleInstance::Role::ExitOlderBlocks && GetConsoleWindow() == nullptr) {
            QMessageBox box(QMessageBox::Information, QStringLiteral("aw-qtui"),
                            QStringLiteral("无法启动：%1").arg(detail), QMessageBox::Ok);
            box.setWindowFlag(Qt::WindowStaysOnTopHint, true);
            box.exec();
        }
        return 0;
    }
    qInfo().noquote() << "[single]" << instanceGuard.lastDetail();

    // 应用主题：加载上次保存的主题，更新语义色并生成全局 QSS
    const QString themeId = loadThemeId();
    gTheme = findTheme(themeId);
    applyThemeColors(*gTheme);
    app.setStyleSheet(gGlobalQss);
    // 程序图标（纯代码渲染，无需额外资源文件）
    // —— 实心折页文档 + 白色 L 形时钟指针，款式可在设置中切换，详见 theme.h makeAppIcon()
    gAppIcon = findAppIcon(loadAppIconId());
    app.setWindowIcon(makeAppIcon());
    qDebug() << "stylesheet set, theme =" << gTheme->id;

    qDebug() << "creating MainWindow...";
    // 本地服务端自动管理：相对路径定位 exe → 端口探测 → 拉起 → 看护 + 自启
    ServerLauncher server;
    const QString url = parser.value(urlOpt);
    const bool isLocalDefault = url.isEmpty() || url == kDefaultServerUrl;
    if (isLocalDefault && loadServerAutoManage()) {
        const QString dataDir = ServerLauncher::defaultServerDataDir();
        server.ensureServerRunning(kServerProbeHost, kServerPort, dataDir);
        if (loadServerAutostart()) {
            const QString exe = ServerLauncher::locateServerExe();
            // 幂等覆盖：每次启动重写为当前 exe 绝对路径，发布目录变更后自启仍指向正确位置
            if (!exe.isEmpty())
                ServerLauncher::installAutostart(exe, dataDir, kServerPort);
        }
        server.setWatch(true, kServerProbeHost, kServerPort, dataDir);
        // 局域网互通（与 LocalSend 同策略）：不主动提权写规则。server 监听 0.0.0.0:5600
        // 后，Windows 会在首次监听时自己弹「允许访问」确认框（普通权限，点一次即建规则）。
        // 这里只做被动检测记条日志，便于日后「同步不通」时排查，绝不弹窗打扰。
        QTimer::singleShot(400, [] {
            if (!ServerLauncher::firewallRuleExists())
                qInfo() << "[main] 尚无 aw-qtui 命名的防火墙放行规则：若局域网同步不通，"
                           "请在系统弹窗中允许 aw-server.exe（或手动放行 5600/TCP + 46000/UDP）。"
                           "系统按 exe 路径自建的规则检测不到，属正常。";
        });
        qInfo() << "[main] 本地服务端管理已启用（监听" << kServerListenHost << ":" << kServerPort << "）";
    }

    // 应用本体自启（HKCU Run 的 aw-qtui 项）：把注册表同步到 ini 里的意图，并修正路径 ——
    // 发布目录每版一个（c:/workshop/aw-qtui-<ver>），不重写就会永远停在被删掉的旧目录上。
    // 截图 / 设置截图模式（arbitrate=false）不碰注册表，保持零副作用。
    if (arbitrate)
        syncAppAutostartOnStartup();

    MainWindow win(url);
    qDebug() << "MainWindow created";

    // 单实例信号只有进入事件循环后才会到达，所以接线放在窗口构造之后即可
    QObject::connect(&instanceGuard, &awqtui::SingleInstance::raiseRequested,
                     &win, &MainWindow::raiseToFront);
    QObject::connect(&instanceGuard, &awqtui::SingleInstance::yieldRequested,
                     &win, &MainWindow::requestQuitForYield);

    // 开机自启带 --hidden：不显示主窗口，直接驻留托盘（托盘图标在 MainWindow 构造里已建好，
    // 全局热键 / 服务端看护 / 局域网同步也都不依赖窗口可见）
    if (parser.isSet(hiddenOpt)) {
        qInfo() << "[main] --hidden：主窗口不显示，仅驻留托盘";
    } else {
        win.show();
    }
    // 自启路径的唯一可观测事实：--hidden 时这里必须是 false（窗口只是没显示，进程照常在跑）
    qInfo() << "[main] 主窗口可见性 =" << win.isVisible() << "（--hidden 时应为 false）";
    qDebug() << "win.show() done, entering exec";

    const QString shotDir = parser.value(shotOpt);
    if (!shotDir.isEmpty()) {
        QDir().mkpath(shotDir);
        const int shotDelay = qMax(0, parser.value(shotDelayOpt).toInt());
        QTimer::singleShot(shotDelay, &win, [&win, &app, shotDir] {
            win.grab().save(shotDir + QStringLiteral("/inbox.png"));
            win.switchPage(2); // Todo（PAGE_TODO=2；3 是 PAGE_FOCUS_TIMER，未登记栈映射，switchPage 会直接 return）
            QTimer::singleShot(600, &win, [&win, &app, shotDir] {
                win.grab().save(shotDir + QStringLiteral("/todo.png"));
                win.switchPage(1); // Timeline（沿用原 sync.png 命名，保持测试脚本兼容）
                QTimer::singleShot(600, &win, [&win, &app, shotDir] {
                    win.grab().save(shotDir + QStringLiteral("/sync.png"));
                    app.quit();
                });
            });
        });
    }

    // 设置对话框截图（测试用）：直接构造对话框，抓图后退出
    const QString shotSettingsDir = parser.value(shotSettingsOpt);
    if (!shotSettingsDir.isEmpty()) {
        QDir().mkpath(shotSettingsDir);
        const int shotDelay = qMax(0, parser.value(shotDelayOpt).toInt());
        QTimer::singleShot(shotDelay, &win, [&app, shotSettingsDir] {
            // 对话框须在堆上存活到截图完成：栈对象会在 lambda 结束时销毁，导致
            // 内部 QTimer（context=dlg）被取消，截图永不执行、进程挂起。
            auto *dlg = new SettingsDialog(loadShortcuts(), loadThemeId(), loadUiEffects(),
                                           loadAppIconId());
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
            QTimer::singleShot(600, dlg, [dlg, &app, shotSettingsDir] {
                dlg->grab().save(shotSettingsDir + QStringLiteral("/settings.png"));
                app.quit();
            });
        });
    }

    try {
        return QApplication::exec();
    } catch (const std::bad_array_new_length &e) {
        qCritical() << "FATAL std::bad_array_new_length:" << e.what();
        QMessageBox::critical(nullptr, QStringLiteral("崩溃"),
            QStringLiteral("捕获到 std::bad_array_new_length 异常：%1\n\n这通常是因为某处 new[]/resize 传入了负数或溢出的大小。").arg(QString::fromUtf8(e.what())));
        return 1;
    } catch (const std::bad_alloc &e) {
        qCritical() << "FATAL std::bad_alloc:" << e.what();
        QMessageBox::critical(nullptr, QStringLiteral("崩溃"),
            QStringLiteral("内存分配失败：%1").arg(QString::fromUtf8(e.what())));
        return 1;
    } catch (const std::exception &e) {
        qCritical() << "FATAL std::exception:" << e.what();
        QMessageBox::critical(nullptr, QStringLiteral("崩溃"),
            QStringLiteral("未捕获异常：%1").arg(QString::fromUtf8(e.what())));
        return 1;
    } catch (...) {
        qCritical() << "FATAL unknown exception";
        QMessageBox::critical(nullptr, QStringLiteral("崩溃"), QStringLiteral("未知类型异常"));
        return 1;
    }
}
