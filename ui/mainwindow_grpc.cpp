#include "./ui_mainwindow.h"
#include "mainwindow.h"

#include "db/Database.hpp"
#include "db/ConfigBuilder.hpp"
#include "db/traffic/TrafficLooper.hpp"
#include "rpc/gRPC.h"
#include "ui/widget/MessageBoxTimer.h"

#include <QTimer>
#include <QThread>
#include <QInputDialog>
#include <QPushButton>
#include <QDesktopServices>
#include <QMessageBox>
#include <QDialog>
#include <QLabel>
#include <QVBoxLayout>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QTextBrowser>
#include <QIcon>
#include <QPixmap>
#include <QUrl>
#include <QCursor>
#include <QProcess>
#include <QRegularExpression>
#include <functional>

// ext core

std::list<std::shared_ptr<SboxXD_sys::ExternalProcess>> CreateExtCFromExtR(const std::list<std::shared_ptr<SboxXD_fmt::ExternalBuildResult>> &extRs, bool start) {
    // plz run and start in same thread
    std::list<std::shared_ptr<SboxXD_sys::ExternalProcess>> l;
    for (const auto &extR: extRs) {
        std::shared_ptr<SboxXD_sys::ExternalProcess> extC(new SboxXD_sys::ExternalProcess());
        extC->tag = extR->tag;
        extC->program = extR->program;
        extC->arguments = extR->arguments;
        extC->env = extR->env;
        l.emplace_back(extC);
        //
        if (start) extC->Start();
    }
    return l;
}

// grpc

#ifndef SBX_NO_GRPC
using namespace SboxXD_rpc;
#endif

void MainWindow::setup_grpc() {
#ifndef SBX_NO_GRPC
    // Setup Connection
    defaultClient = new Client(
        [=](const QString &errStr) {
            MW_show_log("[Error] gRPC: " + errStr);
        },
        "127.0.0.1:" + Int2String(SboxXD::dataStore->core_port), SboxXD::dataStore->core_token);

    // Looper
    runOnNewThread([=] { SboxXD_traffic::trafficLooper->Loop(); });
#endif
}

// 测速

inline bool speedtesting = false;
inline QList<QThread *> speedtesting_threads = {};

void MainWindow::speedtest_current_group(int mode, bool test_group) {
    if (speedtesting) {
        MessageBoxWarning(software_name, QObject::tr("The last speed test did not exit completely, please wait. If it persists, please restart the program."));
        return;
    }

    auto profiles = get_selected_or_group();
    if (test_group) profiles = SboxXD::profileManager->CurrentGroup()->ProfilesWithOrder();
    if (profiles.isEmpty()) return;
    auto group = SboxXD::profileManager->CurrentGroup();
    if (group->archive) return;

    // menu_stop_testing
    if (mode == 114514) {
        while (!speedtesting_threads.isEmpty()) {
            auto t = speedtesting_threads.takeFirst();
            if (t != nullptr) t->exit();
        }
        speedtesting = false;
        return;
    }

#ifndef SBX_NO_GRPC
    QStringList full_test_flags;
    if (mode == libcore::FullTest) {
        auto w = new QDialog(this);
        auto layout = new QVBoxLayout(w);
        w->setWindowTitle(tr("Test Options"));
        //
        auto l1 = new QCheckBox(tr("Latency"));
        auto l2 = new QCheckBox(tr("UDP latency"));
        auto l3 = new QCheckBox(tr("Download speed"));
        auto l4 = new QCheckBox(tr("In and Out IP"));
        //
        auto box = new QDialogButtonBox;
        box->setOrientation(Qt::Horizontal);
        box->setStandardButtons(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
        connect(box, &QDialogButtonBox::accepted, w, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, w, &QDialog::reject);
        //
        layout->addWidget(l1);
        layout->addWidget(l2);
        layout->addWidget(l3);
        layout->addWidget(l4);
        layout->addWidget(box);
        if (w->exec() != QDialog::Accepted) {
            w->deleteLater();
            return;
        }
        //
        if (l1->isChecked()) full_test_flags << "1";
        if (l2->isChecked()) full_test_flags << "2";
        if (l3->isChecked()) full_test_flags << "3";
        if (l4->isChecked()) full_test_flags << "4";
        //
        w->deleteLater();
        if (full_test_flags.isEmpty()) return;
    }
    speedtesting = true;

    runOnNewThread([this, profiles, mode, full_test_flags]() {
        QMutex lock_write;
        QSemaphore done; // 每个 worker 彻底退出时 release 一次；控制线程 acquire(threadN) 一次等齐
        int threadN = SboxXD::dataStore->test_concurrent;
        auto profiles_test = profiles; // copy

        // Threads
        // ⚠️ 不要跨线程 unlock 互斥量（Qt 明确不允许，属未定义行为）。这里改用 QSemaphore：
        // 每个 worker 彻底退出时 release 一次，控制线程 acquire(threadN) 一次性等齐。
        // 关键：**每条退出路径**（队列空、!rpcOK）都必须走到 workerQuit，否则计数对不上、
        // 控制线程会永久卡住（原来 `!rpcOK return` 就漏了这一步）。
        auto workerQuit = [&]() {
            speedtesting_threads.removeAll(QObject::thread());
            done.release();
        };
        for (int i = 0; i < threadN; i++) {
            runOnNewThread([&] {
                speedtesting_threads << QObject::thread();

                forever {
                    //
                    lock_write.lock();
                    if (profiles_test.isEmpty()) {
                        lock_write.unlock();
                        break;
                    }
                    auto profile = profiles_test.takeFirst();
                    lock_write.unlock();

                    //
                    libcore::TestReq req;
                    req.set_mode((libcore::TestMode) mode);
                    req.set_timeout(10 * 1000);
                    req.set_url(SboxXD::dataStore->test_latency_url.toStdString());

                    //
                    std::list<std::shared_ptr<SboxXD_sys::ExternalProcess>> extCs;
                    QSemaphore extSem;

                    if (mode == libcore::TestMode::UrlTest || mode == libcore::FullTest) {
                        auto c = BuildConfig(profile, true, false);
                        if (!c->error.isEmpty()) {
                            profile->full_test_report = c->error;
                            profile->Save();
                            auto profileId = profile->id;
                            runOnUiThread([this, profileId] {
                                refresh_proxy_list(profileId);
                            });
                            continue;
                        }
                        //
                        if (!c->extRs.empty()) {
                            runOnUiThread(
                                [&] {
                                    extCs = CreateExtCFromExtR(c->extRs, true);
                                    QThread::msleep(500);
                                    extSem.release();
                                },
                                DS_cores);
                            extSem.acquire();
                        }
                        //
                        auto config = new libcore::LoadConfigReq;
                        config->set_core_config(QJsonObject2QString(c->coreConfig, false).toStdString());
                        req.set_allocated_config(config);
                        req.set_in_address(profile->bean->serverAddress.toStdString());

                        req.set_full_latency(full_test_flags.contains("1"));
                        req.set_full_udp_latency(full_test_flags.contains("2"));
                        req.set_full_speed(full_test_flags.contains("3"));
                        req.set_full_in_out(full_test_flags.contains("4"));

                        req.set_full_speed_url(SboxXD::dataStore->test_download_url.toStdString());
                        req.set_full_speed_timeout(SboxXD::dataStore->test_download_timeout);
                    } else if (mode == libcore::TcpPing) {
                        req.set_address(profile->bean->DisplayAddress().toStdString());
                    }

                    bool rpcOK;
                    auto result = defaultClient->Test(&rpcOK, req);
                    //
                    if (!extCs.empty()) {
                        runOnUiThread(
                            [&] {
                                for (const auto &extC: extCs) {
                                    extC->Kill();
                                }
                                extSem.release();
                            },
                            DS_cores);
                        extSem.acquire();
                    }
                    //
                    if (!rpcOK) break; // 本 worker 到此为止；不能 return —— 会跳过 workerQuit、卡死控制线程

                    if (result.error().empty()) {
                        profile->latency = result.ms();
                        if (profile->latency == 0) profile->latency = 1; // nekoray use 0 to represents not tested
                    } else {
                        profile->latency = -1;
                    }
                    profile->full_test_report = result.full_report().c_str(); // higher priority
                    profile->Save();

                    if (!result.error().empty()) {
                        MW_show_log(tr("[%1] test error: %2").arg(profile->bean->DisplayTypeAndName(), result.error().c_str()));
                    } else {
                        MW_show_log(tr("[%1] 测试成功: %2 ms").arg(profile->bean->DisplayTypeAndName(), Int2String(result.ms())));
                    }

                    auto profileId = profile->id;
                    runOnUiThread([this, profileId] {
                        refresh_proxy_list(profileId);
                    });
                }
                workerQuit();
            });
        }

        // Control：等所有 worker 彻底退出（各自 release 一次）
        done.acquire(threadN);
        speedtesting = false;
        // 每条测试已有单独结果日志，不再输出冗余的 finished 提示
    });
#endif
}

void MainWindow::speedtest_current() {
#ifndef SBX_NO_GRPC
    last_test_time = QTime::currentTime();
    ui->label_running->setText(tr("Testing"));

    runOnNewThread([=] {
        libcore::TestReq req;
        req.set_mode(libcore::UrlTest);
        req.set_timeout(10 * 1000);
        req.set_url(SboxXD::dataStore->test_latency_url.toStdString());

        bool rpcOK;
        auto result = defaultClient->Test(&rpcOK, req);
        if (!rpcOK) return;

        auto latency = result.ms();
        last_test_time = QTime::currentTime();

        runOnUiThread([=] {
            if (!result.error().empty()) {
                MW_show_log(QStringLiteral("UrlTest error: %1").arg(result.error().c_str()));
            }
            if (latency <= 0) {
                ui->label_running->setText(tr("Test Result") + ": " + tr("Unavailable"));
            } else if (latency > 0) {
                ui->label_running->setText(tr("Test Result") + ": " + QStringLiteral("%1 ms").arg(latency));
            }
        });
    });
#endif
}

void MainWindow::stop_core_daemon() {
#ifndef SBX_NO_GRPC
    SboxXD_rpc::defaultClient->Exit();
#endif
}

void MainWindow::ping_current() {
    auto group = SboxXD::profileManager->CurrentGroup();
    if (group == nullptr) return;
    auto profiles = group->Profiles();
    if (profiles.isEmpty()) return;

    // 遍历全组 ping，受限并发（test_concurrent），每个节点结果独立写回
    struct PingState {
        QList<std::shared_ptr<SboxXD::ProxyEntity>> profiles;
        int started = 0;
        int finished = 0;
        int maxConcurrent = 8;
        std::function<void()> kick;
    };

    auto st = std::make_shared<PingState>();
    st->profiles = profiles;
    st->maxConcurrent = SboxXD::dataStore->test_concurrent > 0 ? SboxXD::dataStore->test_concurrent : 8;

    // ⚠️ kick 不能再按值捕获 st（= shared_ptr<PingState>）：kick 存在 st->kick 里、
    // 又持有 st → 自引用环，PingState 永远不释放（每次 Ping 漏一个）。
    // 改成捕获 weak_ptr：kick 调用期间才临时 lock 出强引用；真正把 PingState 保活的
    // 是每个收尾回调里按值捕获的 st（全部 Ping 结束、最后一个回调释放后即回收）。
    st->kick = [this, wst = std::weak_ptr<PingState>(st)]() {
        auto st = wst.lock(); // 本次调用期间的强引用
        if (!st) return;
        while (st->started < st->profiles.size() && (st->started - st->finished) < st->maxConcurrent) {
            auto profile = st->profiles[st->started];
            st->started++;
            auto host = profile->bean->serverAddress;
            if (host.isEmpty()) {
                st->finished++;
                continue;
            }
            // serverAddress 形如 "-xxx" 会被 ping 当成选项，跳过（避免参数注入）
            if (host.startsWith("-")) {
                st->finished++;
                continue;
            }
            MW_show_log(tr("[Ping] %1 (%2)").arg(profile->bean->DisplayTypeAndName(), host));
            auto p = new QProcess(this);
            // output 改用 shared_ptr：readyRead 与收尾回调共用，收尾时不必手动 delete，
            // 也就不会出现"删掉之后 readyRead 又写一次"的 use-after-free。
            auto output = std::make_shared<QString>();
            p->setProcessChannelMode(QProcess::MergedChannels);
            connect(p, &QProcess::readyReadStandardOutput, this, [=] {
                auto out = QString::fromLocal8Bit(p->readAllStandardOutput());
                *output += out;
                MW_show_log_ext_vt100(out);
            });
            // 收尾只做一次：正常退出走 finished；**启动失败（FailedToStart）Qt 只发
            // errorOccurred、不发 finished**，必须在那边也收尾，否则 output 泄漏、
            // finished 不增、并发窗口被永久占住 → 整组剩余节点静默不再 ping。
            auto done = std::make_shared<bool>(false);
            auto finishOne = [this, st, profile, output, p, done](int exitCode) {
                if (*done) return;
                *done = true;
                // 解析平均延迟（Windows 中文/英文 + Linux rtt），同步写入"测试结果"列
                QRegularExpression re("(?:平均|Average)\\s*=\\s*(\\d+)\\s*ms");
                auto m = re.match(*output);
                int pingMs = 0;
                if (m.hasMatch()) {
                    pingMs = m.captured(1).toInt();
                } else {
                    // Linux: round-trip min/avg/max = a/b/c ms
                    QRegularExpression re2("=\\s*[\\d.]+/([\\d.]+)/");
                    auto m2 = re2.match(*output);
                    if (m2.hasMatch()) pingMs = (int) m2.captured(1).toDouble();
                }
                if (pingMs > 0) {
                    profile->latency = pingMs;
                    profile->Save();
                    auto pid = profile->id;
                    runOnUiThread([this, pid] { refresh_proxy_list(pid); });
                }
                if (exitCode >= 0) MW_show_log(tr("[Ping] finished (exit %1)").arg(exitCode));
                p->deleteLater();
                st->finished++;
                st->kick(); // 推进下一个
            };
            connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                    [=](int code, QProcess::ExitStatus) { finishOne(code); });
            connect(p, &QProcess::errorOccurred, this, [=](QProcess::ProcessError err) {
                if (err == QProcess::FailedToStart) finishOne(-1);
            });
#ifdef Q_OS_WIN
            p->start("ping", QStringList{"-n", "4", host});
#else
            p->start("ping", QStringList{"-c", "4", host});
#endif
        }
    };

    st->kick();
}

void MainWindow::sbx_start(int _id) {
    if (SboxXD::dataStore->prepare_exit) return;

    auto ents = get_now_selected_list();
    auto ent = (_id < 0 && !ents.isEmpty()) ? ents.first() : SboxXD::profileManager->GetProfile(_id);
    if (ent == nullptr) return;

    if (select_mode) {
        emit profile_selected(ent->id);
        select_mode = false;
        refresh_status();
        return;
    }

    auto group = SboxXD::profileManager->GetGroup(ent->gid);
    if (group == nullptr || group->archive) return;

    auto result = BuildConfig(ent, false, false);
    if (!result->error.isEmpty()) {
        MessageBoxWarning("BuildConfig return error", result->error);
        return;
    }

    auto sbx_start_stage2 = [=] {
#ifndef SBX_NO_GRPC
        libcore::LoadConfigReq req;
        req.set_core_config(QJsonObject2QString(result->coreConfig, false).toStdString());
        req.set_enable_nekoray_connections(SboxXD::dataStore->connection_statistics);
        if (SboxXD::dataStore->traffic_loop_interval > 0) {
            req.add_stats_outbounds("proxy");
            req.add_stats_outbounds("bypass");
        }
        //
        bool rpcOK;
        QString error = defaultClient->Start(&rpcOK, req);
        if (rpcOK && !error.isEmpty()) {
            runOnUiThread([=] { MessageBoxWarning("LoadConfig return error", error); });
            return false;
        } else if (!rpcOK) {
            return false;
        }
        //
        SboxXD_traffic::trafficLooper->proxy = result->outboundStat.get();
        SboxXD_traffic::trafficLooper->items = result->outboundStats;
        SboxXD::dataStore->ignoreConnTag = result->ignoreConnTag;
        SboxXD_traffic::trafficLooper->loop_enabled = true;
#endif

        runOnUiThread(
            [=] {
                auto extCs = CreateExtCFromExtR(result->extRs, true);
                SboxXD_sys::running_ext.splice(SboxXD_sys::running_ext.end(), extCs);
            },
            DS_cores);

        SboxXD::dataStore->UpdateStartedId(ent->id);
        running = ent;

        runOnUiThread([=] {
            refresh_status();
            refresh_proxy_list(ent->id);
        });

        return true;
    };

    if (!mu_starting.tryLock()) {
        MessageBoxWarning(software_name, "Another profile is starting...");
        return;
    }
    if (!mu_stopping.tryLock()) {
        MessageBoxWarning(software_name, "Another profile is stopping...");
        mu_starting.unlock();
        return;
    }
    mu_stopping.unlock();

    // check core state
    if (!SboxXD::dataStore->core_running) {
        runOnUiThread(
            [=] {
                MW_show_log("Try to start the config, but the core has not listened to the grpc port, so restart it...");
                core_process->start_profile_when_core_is_up = ent->id;
                core_process->Restart();
            },
            DS_cores);
        mu_starting.unlock();
        return; // let CoreProcess call sbx_start when core is up
    }

    // timeout message
    auto restartMsgbox = new QMessageBox(QMessageBox::Question, software_name, tr("If there is no response for a long time, it is recommended to restart the software."),
                                         QMessageBox::Yes | QMessageBox::No, this);
    connect(restartMsgbox, &QMessageBox::accepted, this, [=] { MW_dialog_message("", "RestartProgram"); });
    auto restartMsgboxTimer = new MessageBoxTimer(this, restartMsgbox, 5000);

    runOnNewThread([=] {
        // stop current running
        if (SboxXD::dataStore->started_id >= 0) {
            runOnUiThread([=] { sbx_stop(false, true); });
            sem_stopped.acquire();
        }
        // do start
        MW_show_log(">>>>>>>> " + tr("Starting profile %1").arg(ent->bean->DisplayTypeAndName()));
        if (!sbx_start_stage2()) {
            MW_show_log("<<<<<<<< " + tr("Failed to start profile %1").arg(ent->bean->DisplayTypeAndName()));
        }
        mu_starting.unlock();
        // cancel timeout
        runOnUiThread([=] {
            restartMsgboxTimer->cancel();
            restartMsgboxTimer->deleteLater();
            restartMsgbox->deleteLater();
#ifdef Q_OS_LINUX
            // Check systemd-resolved
            if (SboxXD::dataStore->spmode_vpn && SboxXD::dataStore->routing->direct_dns.startsWith("local") && ReadFileText("/etc/resolv.conf").contains("systemd-resolved")) {
                MW_show_log("[Warning] The default Direct DNS may not works with systemd-resolved, you may consider change your DNS settings.");
            }
#endif
        });
    });
}

void MainWindow::sbx_stop(bool crash, bool sem) {
    auto id = SboxXD::dataStore->started_id;
    if (id < 0) {
        if (sem) sem_stopped.release();
        return;
    }

    auto sbx_stop_stage2 = [=] {
        runOnUiThread(
            [=] {
                while (!SboxXD_sys::running_ext.empty()) {
                    auto extC = SboxXD_sys::running_ext.front();
                    extC->Kill();
                    SboxXD_sys::running_ext.pop_front();
                }
            },
            DS_cores);

#ifndef SBX_NO_GRPC
        SboxXD_traffic::trafficLooper->loop_enabled = false;
        SboxXD_traffic::trafficLooper->loop_mutex.lock();
        if (SboxXD::dataStore->traffic_loop_interval != 0) {
            SboxXD_traffic::trafficLooper->UpdateAll();
            for (const auto &item: SboxXD_traffic::trafficLooper->items) {
                // 节点可能已被删除（items 里还留着旧 id）→ GetProfile 可能返回空，别直接解引用
                auto p = SboxXD::profileManager->GetProfile(item->id);
                if (p != nullptr) p->Save();
                runOnUiThread([=] { refresh_proxy_list(item->id); });
            }
        }
        SboxXD_traffic::trafficLooper->loop_mutex.unlock();

        if (!crash) {
            bool rpcOK;
            QString error = defaultClient->Stop(&rpcOK);
            if (rpcOK && !error.isEmpty()) {
                runOnUiThread([=] { MessageBoxWarning("Stop return error", error); });
                return false;
            } else if (!rpcOK) {
                return false;
            }
        }
#endif

        SboxXD::dataStore->UpdateStartedId(-1919);
        SboxXD::dataStore->need_keep_vpn_off = false;
        running = nullptr;

        runOnUiThread([=] {
            refresh_status();
            refresh_proxy_list(id);
        });

        return true;
    };

    if (!mu_stopping.tryLock()) {
        if (sem) sem_stopped.release();
        return;
    }

    // timeout message
    auto restartMsgbox = new QMessageBox(QMessageBox::Question, software_name, tr("If there is no response for a long time, it is recommended to restart the software."),
                                         QMessageBox::Yes | QMessageBox::No, this);
    connect(restartMsgbox, &QMessageBox::accepted, this, [=] { MW_dialog_message("", "RestartProgram"); });
    auto restartMsgboxTimer = new MessageBoxTimer(this, restartMsgbox, 5000);

    runOnNewThread([=] {
        // do stop
        // running 可能已被 stage2 置空（或从没设过），解引用前必须判空
        MW_show_log(">>>>>>>> " + tr("Stopping profile %1").arg(running != nullptr ? running->bean->DisplayTypeAndName() : QStringLiteral("?")));
        if (!sbx_stop_stage2()) {
            MW_show_log("<<<<<<<< " + tr("Failed to stop, please restart the program."));
        }
        mu_stopping.unlock();
        if (sem) sem_stopped.release();
        // cancel timeout
        runOnUiThread([=] {
            restartMsgboxTimer->cancel();
            restartMsgboxTimer->deleteLater();
            restartMsgbox->deleteLater();
        });
    });
}

namespace {

// 去掉行内 Markdown 标记（加粗、反引号、链接、标题符号），避免用户直接看到 ** 或 `
QString cleanUpdateInline(QString text) {
    text.replace(QRegularExpression(QStringLiteral("\\[([^\\]]+)\\]\\([^\\)]+\\)")), QStringLiteral("\\1"));
    text.remove(QRegularExpression(QStringLiteral("<[^>]+>")));
    text.remove(QStringLiteral("**"));
    text.remove(QStringLiteral("__"));
    text.remove(QChar('`'));
    text.remove(QStringLiteral("~~"));
    text.replace(QRegularExpression(QStringLiteral("^\\s{0,3}#{1,6}\\s*")), QString());
    text.replace(QRegularExpression(QStringLiteral("^\\s*(?:[-*+•]|\\d+[\\.、])\\s+")), QString());
    return text.simplified();
}

// 安装包文件名、迁移、验签等属于手动安装详情，不在常规更新摘要中展示
bool isUpdateDetailOnlyLine(const QString &plain, const QString &raw) {
    const QString l = plain.toLower();
    static const QStringList keys = {
        QStringLiteral(".zip"), QStringLiteral(".tar.gz"), QStringLiteral(".appimage"),
        QStringLiteral("minisig"), QStringLiteral("localappdata"), QStringLiteral("nekoboxpro"),
        QStringLiteral("-appdata"), QStringLiteral("sha256")
    };
    for (const auto &k : keys) {
        if (l.contains(k)) return true;
    }
    static const QStringList cjkKeys = {
        QStringLiteral("数据目录"), QStringLiteral("便携"), QStringLiteral("迁移"),
        QStringLiteral("验签"), QStringLiteral("签名"), QStringLiteral("解压"),
        QStringLiteral("安装包"), QStringLiteral("手动安装"), QStringLiteral("下载包"),
        QStringLiteral("数据继承"), QStringLiteral("重新导入")
    };
    for (const auto &k : cjkKeys) {
        if (plain.contains(k)) return true;
    }
    const QString r = raw.toLower();
    return r.contains("<details") || r.contains("</details") || r.contains("<summary");
}

void parseUpdateNotesForDialog(const QString &rawNote, QStringList &summaryItems, QString &detailMarkdown) {
    const QStringList lines = rawNote.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    const bool hasSummarySection = rawNote.contains(QStringLiteral("本次更新")) ||
                                   rawNote.contains(QStringLiteral("What's Changed"), Qt::CaseInsensitive);
    QStringList sectionBullets;
    QStringList looseBullets;
    QStringList looseText;
    QStringList detailLines;
    bool inDetails = false;
    bool inSummarySection = false;

    for (const QString &rawLine : lines) {
        const QString t = rawLine.trimmed();
        if (t.startsWith("<!--")) continue;
        if (t.startsWith("<details")) { inDetails = true; continue; }
        if (t.contains("</details>")) { inDetails = false; continue; }
        if (t.startsWith("<summary")) continue;
        if (inDetails) {
            detailLines << rawLine;
            continue;
        }
        if (t.isEmpty()) continue;

        if (t.startsWith("#")) {
            inSummarySection = t.contains(QStringLiteral("本次更新")) ||
                               t.contains(QStringLiteral("更新内容")) ||
                               t.contains(QStringLiteral("What's Changed"), Qt::CaseInsensitive);
            continue;
        }

        const QString plain = cleanUpdateInline(t);
        if (plain.isEmpty()) continue;
        if (plain.startsWith("http://") || plain.startsWith("https://")) continue;
        if (t.contains("http://") || t.contains("https://")) {
            // 正文里的链接由底部「查看完整更新日志」承载，不混进更新条目
            continue;
        }
        if (plain.contains(QStringLiteral("已发布")) && plain.contains(QStringLiteral("Released"))) continue;
        if (plain.startsWith(QStringLiteral("更新日志")) || plain.startsWith(QStringLiteral("Changelog"))) continue;

        if (isUpdateDetailOnlyLine(plain, t)) {
            detailLines << rawLine;
            continue;
        }

        const bool bulletish = t.startsWith("- ") || t.startsWith("* ") || t.startsWith("• ") ||
                               QRegularExpression(QStringLiteral("^\\d+[\\.、]\\s")).match(t).hasMatch();
        if (hasSummarySection) {
            if (inSummarySection) sectionBullets << plain;
        } else {
            if (bulletish) looseBullets << plain;
            else if (!plain.contains(QStringLiteral("·"))) looseText << plain;
        }
    }

    summaryItems = sectionBullets.isEmpty() ? (looseBullets.isEmpty() ? looseText : looseBullets) : sectionBullets;
    if (summaryItems.size() > 5) summaryItems = summaryItems.mid(0, 5);
    if (summaryItems.isEmpty()) {
        summaryItems << QObject::tr("本次版本包含维护更新与改进，详情见完整更新日志");
    }
    detailMarkdown = detailLines.join("\n").trimmed();
}

} // namespace

void MainWindow::CheckUpdate() {
    // on new thread...
#ifndef SBX_NO_GRPC
    bool ok;
    libcore::UpdateReq request;
    request.set_action(libcore::UpdateAction::Check);
    request.set_check_pre_release(SboxXD::dataStore->check_include_pre);
    auto response = SboxXD_rpc::defaultClient->Update(&ok, request);
    if (!ok) return;

    auto err = response.error();
    if (!err.empty()) {
        runOnUiThread([=] {
            MessageBoxWarning(QObject::tr("Update"), err.c_str());
        });
        return;
    }

    if (response.release_download_url() == nullptr) {
        runOnUiThread([=] {
            auto dlg = new QDialog(this);
            dlg->setWindowTitle(QObject::tr("Update"));
            auto layout = new QVBoxLayout(dlg);
            layout->setContentsMargins(24, 20, 24, 16);
            auto label = new QLabel(QObject::tr("已是最新版本"), dlg);
            label->setAlignment(Qt::AlignCenter);
            auto ok = new QPushButton(QObject::tr("确定"), dlg);
            ok->setFixedWidth(120);
            layout->addWidget(label);
            layout->addWidget(ok, 0, Qt::AlignHCenter);
            connect(ok, &QPushButton::clicked, dlg, &QDialog::accept);
            dlg->exec();
            dlg->deleteLater();
        });
        return;
    }

    runOnUiThread([=] {
        // 常规更新走内置自动下载；appdata 等场景为手动安装，才展示安装/迁移详情
        auto allow_updater = !SboxXD::dataStore->flag_use_appdata;
        const QString relUrl = QString::fromUtf8(response.release_url().c_str());
        QString latestTag = relUrl.section('/', -1).trimmed();
        if (!QRegularExpression(QStringLiteral("^v?\\d")).match(latestTag).hasMatch()) {
            const QString noteRaw = QString::fromUtf8(response.release_note().c_str());
            auto m = QRegularExpression(QStringLiteral("v?\\d+\\.\\d+\\.\\d+")).match(noteRaw);
            latestTag = m.hasMatch() ? m.captured(0) : QStringLiteral("v?");
        }
        if (!latestTag.startsWith('v')) latestTag.prepend('v');
        const QString currentVer = QStringLiteral("v%1").arg(QString(SBX_VERSION));

        QStringList summaryItems;
        QString detailMarkdown;
        parseUpdateNotesForDialog(QString::fromUtf8(response.release_note().c_str()), summaryItems, detailMarkdown);
        if (!allow_updater) {
            if (detailMarkdown.isEmpty()) {
                detailMarkdown = QStringLiteral("- %1\n- %2")
                    .arg(QString::fromUtf8(response.assets_name().c_str()),
                         tr("签名验证：发布包附 .minisig 签名，校验后解压使用；跨版本迁移请先备份数据目录。"));
            }
        }

        auto dlg = new QDialog(this);
        dlg->setObjectName("updateDialog");
        dlg->setWindowTitle(QObject::tr("发现新版本"));
        dlg->setModal(true);
        dlg->setFixedWidth(500);

        auto layout = new QVBoxLayout(dlg);
        layout->setContentsMargins(26, 24, 26, 22);
        layout->setSpacing(16);

        // 顶部：包图标 + 标题/版本 + 「可更新」标签
        auto headerLayout = new QHBoxLayout();
        headerLayout->setContentsMargins(0, 0, 0, 0);
        headerLayout->setSpacing(14);

        auto iconBadge = new QLabel(dlg);
        iconBadge->setObjectName("lblUpdateIconBadge");
        iconBadge->setFixedSize(50, 50);
        iconBadge->setAlignment(Qt::AlignCenter);
        iconBadge->setPixmap(QIcon(":/icon/update-package.svg").pixmap(26, 26));
        headerLayout->addWidget(iconBadge, 0, Qt::AlignVCenter);

        auto titleCol = new QVBoxLayout();
        titleCol->setContentsMargins(0, 0, 0, 0);
        titleCol->setSpacing(4);
        auto titleLabel = new QLabel(response.is_pre_release() ? tr("发现新版本 (Pre-release)") : tr("发现新版本"), dlg);
        titleLabel->setObjectName("lblUpdateTitle");
        auto subLabel = new QLabel(QStringLiteral("Sbox-XD %1").arg(latestTag), dlg);
        subLabel->setObjectName("lblUpdateSubTitle");
        titleCol->addWidget(titleLabel);
        titleCol->addWidget(subLabel);
        headerLayout->addLayout(titleCol, 1);

        auto badge = new QLabel(tr("可更新"), dlg);
        badge->setObjectName("lblUpdateBadge");
        badge->setAlignment(Qt::AlignCenter);
        headerLayout->addWidget(badge, 0, Qt::AlignVCenter);
        layout->addLayout(headerLayout);

        auto divider = new QFrame(dlg);
        divider->setObjectName("lineUpdateDivider");
        divider->setFrameShape(QFrame::HLine);
        divider->setFixedHeight(1);
        layout->addWidget(divider);

        // 本次更新摘要（3~5 条，纯文本不带 Markdown 符号）
        auto sectionTitle = new QLabel(tr("本次更新"), dlg);
        sectionTitle->setObjectName("lblUpdateSectionTitle");
        layout->addWidget(sectionTitle);

        auto bulletsCol = new QVBoxLayout();
        bulletsCol->setContentsMargins(2, 0, 2, 0);
        bulletsCol->setSpacing(8);
        for (const QString &item : summaryItems) {
            auto row = new QHBoxLayout();
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(8);
            auto dot = new QLabel(QStringLiteral("•"), dlg);
            dot->setObjectName("lblUpdateBullet");
            dot->setAlignment(Qt::AlignTop | Qt::AlignLeft);
            dot->setFixedWidth(10);
            auto text = new QLabel(item, dlg);
            text->setObjectName("lblUpdateItem");
            text->setTextFormat(Qt::PlainText);
            text->setWordWrap(true);
            text->setTextInteractionFlags(Qt::TextSelectableByMouse);
            row->addWidget(dot, 0, Qt::AlignTop);
            row->addWidget(text, 1);
            bulletsCol->addLayout(row);
        }
        layout->addLayout(bulletsCol);

        // 当前版本 → 最新版本
        auto verCol = new QVBoxLayout();
        verCol->setContentsMargins(2, 4, 2, 0);
        verCol->setSpacing(4);
        auto verCaption = new QLabel(tr("当前版本 → 最新版本"), dlg);
        verCaption->setObjectName("lblVerCaption");
        auto verValue = new QLabel(QStringLiteral("%1  →  %2").arg(currentVer, latestTag), dlg);
        verValue->setObjectName("lblVerValue");
        verCol->addWidget(verCaption);
        verCol->addWidget(verValue);
        layout->addLayout(verCol);

        // 仅手动安装 / 跨版本迁移时展示详情
        if (!allow_updater) {
            auto manualTitle = new QLabel(tr("手动安装 / 迁移与验签说明"), dlg);
            manualTitle->setObjectName("lblManualTitle");
            layout->addWidget(manualTitle);
            auto manualBrowser = new QTextBrowser(dlg);
            manualBrowser->setObjectName("manualDetailBrowser");
            manualBrowser->setOpenExternalLinks(false);
            manualBrowser->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            manualBrowser->setMinimumHeight(100);
            manualBrowser->setMaximumHeight(180);
            manualBrowser->setMarkdown(detailMarkdown);
            layout->addWidget(manualBrowser);
        }

        // 底部：左侧文字链接，右侧次按钮 + 唯一蓝色主按钮
        auto bottomLayout = new QHBoxLayout();
        bottomLayout->setContentsMargins(0, 4, 0, 0);
        bottomLayout->setSpacing(10);

        auto fullLogBtn = new QPushButton(tr("查看完整更新日志 ↗"), dlg);
        fullLogBtn->setObjectName("btnUpdateFullLog");
        fullLogBtn->setCursor(Qt::PointingHandCursor);
        fullLogBtn->setFlat(true);
        connect(fullLogBtn, &QPushButton::clicked, dlg, [=]() {
            QDesktopServices::openUrl(QUrl(relUrl));
        });
        bottomLayout->addWidget(fullLogBtn, 0, Qt::AlignVCenter);

        bottomLayout->addStretch(1);

        auto laterBtn = new QPushButton(tr("稍后再说"), dlg);
        laterBtn->setObjectName("btnUpdateLater");
        laterBtn->setCursor(Qt::PointingHandCursor);
        connect(laterBtn, &QPushButton::clicked, dlg, &QDialog::reject);
        bottomLayout->addWidget(laterBtn);

        auto primaryBtn = new QPushButton(allow_updater ? tr("立即更新") : tr("前往下载"), dlg);
        primaryBtn->setObjectName("btnUpdatePrimary");
        primaryBtn->setCursor(Qt::PointingHandCursor);
        primaryBtn->setDefault(true);
        bool doDownload = false;
        connect(primaryBtn, &QPushButton::clicked, dlg, [&]() {
            doDownload = true;
            dlg->accept();
        });
        bottomLayout->addWidget(primaryBtn);

        layout->addLayout(bottomLayout);

        dlg->exec();

        if (doDownload && allow_updater) {
            // Download Update
            runOnNewThread([=] {
                bool ok2;
                libcore::UpdateReq request2;
                request2.set_action(libcore::UpdateAction::Download);
                auto response2 = SboxXD_rpc::defaultClient->Update(&ok2, request2);
                runOnUiThread([=] {
                    if (response2.error().empty()) {
                        auto q = QMessageBox::question(nullptr, QObject::tr("Update"),
                                                       QObject::tr("Update is ready, restart to install?"));
                        if (q == QMessageBox::StandardButton::Yes) {
                            this->exit_reason = 1;
                            on_menu_exit_triggered();
                        }
                    } else {
                        MessageBoxWarning(QObject::tr("Update"), response2.error().c_str());
                    }
                });
            });
        } else if (doDownload && !allow_updater) {
            QDesktopServices::openUrl(QUrl(relUrl));
        }
        dlg->deleteLater();
    });
#endif
}
