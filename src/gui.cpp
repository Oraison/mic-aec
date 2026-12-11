// mic-aec-gui: Qt front end for the echo-cancellation engine.
#include "engine.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLockFile>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>

namespace {

const QString kNodeName = "mic_aec_source";

QString pactl(const QStringList& args) {
    QProcess p;
    p.start("pactl", args);
    if (!p.waitForFinished(3000)) return {};
    return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
}

struct Device {
    QString name, description;
};

// Real capture devices (no monitors, not our own virtual mic) or output sinks.
QList<Device> list_devices(bool sources) {
    QList<Device> out;
    auto doc = QJsonDocument::fromJson(pactl({"-f", "json", "list", sources ? "sources" : "sinks"}).toUtf8());
    for (const auto& v : doc.array()) {
        auto o = v.toObject();
        QString name = o["name"].toString();
        if (name.isEmpty() || name == kNodeName) continue;
        if (sources && (name.endsWith(".monitor") || o["properties"].toObject()["device.class"] == "monitor"))
            continue;
        QString desc = o["description"].toString();
        out.push_back({name, desc.isEmpty() ? name : desc});
    }
    return out;
}

QString autostart_path() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/autostart/mic-aec-gui.desktop";
}

void set_autostart(bool on) {
    QString path = autostart_path();
    if (!on) {
        QFile::remove(path);
        return;
    }
    QDir().mkpath(QFileInfo(path).path());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    f.write(QString("[Desktop Entry]\n"
                    "Type=Application\n"
                    "Name=Echo-Cancelled Mic\n"
                    "Exec=\"%1\" --hidden\n"
                    "Icon=audio-input-microphone\n"
                    "X-GNOME-Autostart-enabled=true\n")
                .arg(QApplication::applicationFilePath())
                .toUtf8());
}

class Meter : public QProgressBar {
public:
    explicit Meter(QWidget* parent = nullptr) : QProgressBar(parent) {
        setRange(-600, 0);  // tenths of a dB
        setTextVisible(true);
        set(-120);
    }
    void set(float db) {
        setValue(std::lround(std::clamp(db, -60.f, 0.f) * 10));
        setFormat(db <= -119 ? QString("—") : QString::asprintf("%.1f dB", db));
    }
};

class Window : public QWidget {
public:
    Window() {
        setWindowTitle("Echo-Cancelled Mic");
        setWindowIcon(QIcon::fromTheme("audio-input-microphone"));

        // ---- devices
        mic_box_ = new QComboBox;
        spk_box_ = new QComboBox;
        auto* refresh = new QPushButton(QIcon::fromTheme("view-refresh"), "");
        refresh->setToolTip("장치 목록 새로고침");
        auto* dev_form = new QFormLayout;
        auto* mic_row = new QHBoxLayout;
        mic_row->addWidget(mic_box_, 1);
        mic_row->addWidget(refresh);
        dev_form->addRow("마이크", mic_row);
        dev_form->addRow("스피커", spk_box_);
        auto* dev_group = new QGroupBox("장치");
        dev_group->setLayout(dev_form);

        // ---- processing
        aec_ = new QCheckBox("에코 제거 (스피커 소리 빼기)");
        ns_ = new QComboBox;
        ns_->addItems({"끄기", "약하게", "보통", "강하게", "매우 강하게"});
        agc_ = new QCheckBox("자동 음량 조절 (AGC)");
        hpf_ = new QCheckBox("저음 잡음 필터 (하이패스)");
        gain_ = new QSlider(Qt::Horizontal);
        gain_->setRange(-20, 20);
        gain_->setPageStep(3);
        gain_label_ = new QLabel;
        gain_label_->setMinimumWidth(60);
        auto* gain_row = new QHBoxLayout;
        gain_row->addWidget(gain_, 1);
        gain_row->addWidget(gain_label_);
        auto* proc_form = new QFormLayout;
        proc_form->addRow(aec_);
        proc_form->addRow("잡음 제거", ns_);
        proc_form->addRow("마이크 게인", gain_row);
        proc_form->addRow(agc_);
        proc_form->addRow(hpf_);
        auto* proc_group = new QGroupBox("처리");
        proc_group->setLayout(proc_form);

        // ---- monitor
        mic_m_ = new Meter;
        spk_m_ = new Meter;
        out_m_ = new Meter;
        delay_ = new QLabel;
        reduce_ = new QLabel;
        status_ = new QLabel;
        status_->setWordWrap(true);
        auto* mon = new QGridLayout;
        mon->addWidget(new QLabel("마이크 입력"), 0, 0);
        mon->addWidget(mic_m_, 0, 1);
        mon->addWidget(new QLabel("스피커 출력"), 1, 0);
        mon->addWidget(spk_m_, 1, 1);
        mon->addWidget(new QLabel("처리 결과"), 2, 0);
        mon->addWidget(out_m_, 2, 1);
        mon->addWidget(delay_, 3, 0, 1, 2);
        mon->addWidget(reduce_, 4, 0, 1, 2);
        mon->addWidget(status_, 5, 0, 1, 2);
        auto* mon_group = new QGroupBox("상태");
        mon_group->setLayout(mon);

        // ---- bottom
        start_ = new QPushButton;
        autostart_ = new QCheckBox("로그인할 때 자동 실행");
        to_tray_ = new QCheckBox("창을 닫으면 트레이로");
        auto* bottom = new QHBoxLayout;
        bottom->addWidget(autostart_);
        bottom->addWidget(to_tray_);
        bottom->addStretch();
        bottom->addWidget(start_);

        auto* root = new QVBoxLayout(this);
        root->addWidget(dev_group);
        root->addWidget(proc_group);
        root->addWidget(mon_group);
        root->addLayout(bottom);
        resize(480, 0);

        load();
        refresh_devices();

        connect(refresh, &QPushButton::clicked, this, [this] { refresh_devices(); });
        connect(mic_box_, &QComboBox::activated, this, [this] { devices_changed(); });
        connect(spk_box_, &QComboBox::activated, this, [this] { devices_changed(); });
        connect(aec_, &QCheckBox::toggled, this, [this](bool on) {
            engine_.set_bypass(!on);
            save();
            update_tray();
        });
        connect(ns_, &QComboBox::currentIndexChanged, this, [this] { settings_changed(); });
        connect(agc_, &QCheckBox::toggled, this, [this] { settings_changed(); });
        connect(hpf_, &QCheckBox::toggled, this, [this] { settings_changed(); });
        connect(gain_, &QSlider::valueChanged, this, [this] {
            update_gain_label();
            settings_changed();
        });
        connect(start_, &QPushButton::clicked, this, [this] {
            if (engine_.running()) stop_engine();
            else start_engine();
            save();
        });
        connect(autostart_, &QCheckBox::toggled, this, [this](bool on) {
            set_autostart(on);
            save();
        });
        connect(to_tray_, &QCheckBox::toggled, this, [this] { save(); });

        setup_tray();

        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { tick(); });
        timer->start(100);

        update_gain_label();
        if (QSettings().value("running", true).toBool()) start_engine();
        update_controls();
    }

protected:
    void closeEvent(QCloseEvent* e) override {
        if (to_tray_->isChecked() && tray_ && tray_->isVisible() && !quitting_) {
            hide();
            e->ignore();
            return;
        }
        quitting_ = true;
        e->accept();
        QApplication::quit();
    }

private:
    Settings current_settings() const {
        Settings s;
        s.ns = ns_->currentIndex() - 1;
        s.agc = agc_->isChecked();
        s.hpf = hpf_->isChecked();
        s.mic_gain_db = gain_->value();
        return s;
    }

    void load() {
        QSettings q;
        const QSignalBlocker b1(aec_), b2(ns_), b3(agc_), b4(hpf_), b5(gain_), b6(autostart_), b7(to_tray_);
        aec_->setChecked(!q.value("bypass", false).toBool());
        ns_->setCurrentIndex(q.value("ns", -1).toInt() + 1);
        agc_->setChecked(q.value("agc", false).toBool());
        hpf_->setChecked(q.value("hpf", true).toBool());
        gain_->setValue(q.value("gain", 0).toInt());
        autostart_->setChecked(QFile::exists(autostart_path()));
        to_tray_->setChecked(q.value("to_tray", true).toBool());
        engine_.set_bypass(!aec_->isChecked());
    }

    void save() {
        QSettings q;
        q.setValue("mic", mic_box_->currentData().toString());
        q.setValue("ref", spk_box_->currentData().toString());
        q.setValue("bypass", !aec_->isChecked());
        q.setValue("ns", ns_->currentIndex() - 1);
        q.setValue("agc", agc_->isChecked());
        q.setValue("hpf", hpf_->isChecked());
        q.setValue("gain", gain_->value());
        q.setValue("to_tray", to_tray_->isChecked());
        q.setValue("running", engine_.running());
    }

    void fill_box(QComboBox* box, const QList<Device>& devs, const QString& def, const QString& wanted) {
        box->clear();
        QString def_desc = def;
        for (auto& d : devs)
            if (d.name == def) def_desc = d.description;
        box->addItem(QString("시스템 기본값 (%1)").arg(def_desc.isEmpty() ? "없음" : def_desc), QString());
        for (auto& d : devs) box->addItem(d.description, d.name);
        int i = box->findData(wanted);
        if (i < 0 && !wanted.isEmpty()) {  // remembered device is unplugged: keep it selectable
            box->addItem(QString("%1 (연결 안 됨)").arg(wanted), wanted);
            i = box->count() - 1;
        }
        box->setCurrentIndex(std::max(i, 0));
    }

    void refresh_devices() {
        QSettings q;
        QString mic = mic_box_->count() ? mic_box_->currentData().toString() : q.value("mic").toString();
        QString ref = spk_box_->count() ? spk_box_->currentData().toString() : q.value("ref").toString();
        fill_box(mic_box_, list_devices(true), default_source(), mic);
        fill_box(spk_box_, list_devices(false), pactl({"get-default-sink"}), ref);
    }

    QString default_source() {
        QString s = pactl({"get-default-source"});
        return s == kNodeName ? QString() : s;
    }

    void devices_changed() {
        save();
        if (engine_.running()) start_engine();
    }

    void settings_changed() {
        engine_.set_settings(current_settings());
        save();
    }

    void update_gain_label() { gain_label_->setText(QString("%1%2 dB").arg(gain_->value() > 0 ? "+" : "").arg(gain_->value())); }

    void start_engine() {
        Engine::Devices dev;
        dev.mic = mic_box_->currentData().toString().toStdString();
        dev.ref = spk_box_->currentData().toString().toStdString();
        // Resolve "default" now so the mic stream can never record our own output.
        if (dev.mic.empty()) dev.mic = default_source().toStdString();
        if (dev.ref.empty()) dev.ref = pactl({"get-default-sink"}).toStdString();
        if (dev.mic.empty()) {
            error_ = "기본 마이크를 찾을 수 없습니다. 마이크를 직접 선택하세요.";
            update_controls();
            return;
        }
        std::string err;
        error_.clear();
        if (!engine_.start(dev, current_settings(), &err)) error_ = QString::fromStdString(err);
        update_controls();
    }

    void stop_engine() {
        engine_.stop();
        update_controls();
    }

    void update_controls() {
        bool run = engine_.running();
        start_->setText(run ? "중지" : "시작");
        start_->setIcon(QIcon::fromTheme(run ? "media-playback-stop" : "media-playback-start"));
        if (!run) {
            mic_m_->set(-120);
            spk_m_->set(-120);
            out_m_->set(-120);
            delay_->setText("지연: —");
            reduce_->setText("에코 감소: —");
            status_->setText(error_.isEmpty() ? "중지됨" : "오류: " + error_);
        }
        update_tray();
    }

    void tick() {
        if (!engine_.running()) return;
        auto& st = engine_.stats();
        float mic = st.mic_db, ref = st.ref_db, out = st.out_db;
        mic_m_->set(mic);
        spk_m_->set(ref);
        out_m_->set(out);

        int d = st.delay_ms;
        delay_->setText(d > 0 ? QString("스피커→마이크 지연: %1 ms").arg(d) : "스피커→마이크 지연: 찾는 중…");

        if (!aec_->isChecked()) reduce_->setText("에코 감소: 꺼짐 (원본 그대로 출력)");
        else if (ref < -60) reduce_->setText("에코 감소: 스피커가 조용함");
        else reduce_->setText(QString("에코 감소: %1 dB  (말하는 중이면 0에 가까운 게 정상)").arg(mic - out, 0, 'f', 1));

        QString states = QString("마이크 %1 · 스피커 %2 · 가상 마이크 %3")
                             .arg(stream_state_name(st.state[0]), stream_state_name(st.state[1]),
                                  stream_state_name(st.state[2]));
        QString sync = QString("클럭 보정  ref 부족 %1 · 재동기 %2 · out 부족 %3 · 버림 %4")
                           .arg(st.ref_underruns.load())
                           .arg(st.ref_resyncs.load())
                           .arg(st.out_underruns.load())
                           .arg(st.out_drops.load());
        status_->setText(states + "\n" + sync);
    }

    void setup_tray() {
        if (!QSystemTrayIcon::isSystemTrayAvailable()) {
            to_tray_->setEnabled(false);
            return;
        }
        tray_ = new QSystemTrayIcon(this);
        auto* menu = new QMenu(this);
        menu->addAction("열기", this, [this] { show_window(); });
        tray_aec_ = menu->addAction("에코 제거");
        tray_aec_->setCheckable(true);
        connect(tray_aec_, &QAction::triggered, this, [this](bool on) { aec_->setChecked(on); });
        menu->addSeparator();
        menu->addAction("종료", this, [this] {
            quitting_ = true;
            close();
        });
        tray_->setContextMenu(menu);
        connect(tray_, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger) {
                if (isVisible()) hide();
                else show_window();
            }
        });
        tray_->show();
    }

    void update_tray() {
        if (!tray_) return;
        bool active = engine_.running() && aec_->isChecked();
        tray_->setIcon(QIcon::fromTheme(active ? "audio-input-microphone" : "microphone-sensitivity-muted",
                                        QIcon::fromTheme("audio-input-microphone")));
        tray_->setToolTip(!engine_.running() ? "Echo-Cancelled Mic: 중지됨"
                          : active           ? "Echo-Cancelled Mic: 에코 제거 켜짐"
                                             : "Echo-Cancelled Mic: 에코 제거 꺼짐");
        tray_aec_->setChecked(aec_->isChecked());
    }

    void show_window() {
        show();
        raise();
        activateWindow();
    }

    Engine engine_;
    QString error_;
    bool quitting_ = false;

    QComboBox *mic_box_, *spk_box_, *ns_;
    QCheckBox *aec_, *agc_, *hpf_, *autostart_, *to_tray_;
    QSlider* gain_;
    QLabel *gain_label_, *delay_, *reduce_, *status_;
    Meter *mic_m_, *spk_m_, *out_m_;
    QPushButton* start_;
    QSystemTrayIcon* tray_ = nullptr;
    QAction* tray_aec_ = nullptr;
};

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setOrganizationName("mic-aec");
    QApplication::setApplicationName("mic-aec");
    QApplication::setDesktopFileName("mic-aec");
    QApplication::setQuitOnLastWindowClosed(false);

    QLockFile lock(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/mic-aec-gui.lock");
    if (!lock.tryLock(100)) {
        QMessageBox::information(nullptr, "Echo-Cancelled Mic", "이미 실행 중입니다. 트레이 아이콘을 확인하세요.");
        return 0;
    }

    Window w;
    if (!app.arguments().contains("--hidden") || !QSystemTrayIcon::isSystemTrayAvailable()) w.show();
    return app.exec();
}
