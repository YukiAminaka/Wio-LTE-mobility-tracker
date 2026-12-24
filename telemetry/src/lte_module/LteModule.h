#pragma once
#include <cstddef>
#include <cstdint>
#include <WioLTEforArduino.h>

// Wio LTE のセルラー接続（電源投入 → モジュール起動 → PDP 接続 → ソケット）をまとめたクラス。
//
// 送信方式は Config::transport で選ぶ。
//   Udp  : UDP データグラムを 1 レコード 1 パケットで送る（例: SORACOM Harvest harvest.soracom.io:8514）
//   Mqtt : TCP 上に MQTT 3.1.1 で接続し、QoS 0 で PUBLISH する（例: SORACOM Beam beam.soracom.io:1883）
//
// 使い方:
//   setup()        : lte.init()        … I/O 初期化と FreeRTOS 用 delay 関数の登録（スケジューラ開始前）
//   CellularTask() : lte.connect()     … モジュール起動から送信できる状態まで（数十秒かかる）
//                    lte.send(...)     … 開いたままの接続で送信
//                    lte.maintain()    … 送信の合間に呼ぶ（MQTT の keep alive）
//
// send() / maintain() が失敗すると接続を閉じて未接続扱いにするので、呼び出し側は
// isConnected() が false なら connect() をやり直す。
class LteModule {
public:
    enum class Transport { Udp, Mqtt };

    struct Config {
        const char* apn = "soracom.io";
        const char* user = "sora";
        const char* password = "sora";
        Transport transport = Transport::Udp;
        const char* host = "harvest.soracom.io";
        int port = 8514;

        // ---- MQTT のみ ----
        const char* mqttTopic = "telemetry";
        // nullptr なら SIM の IMSI を使う（ブローカー上で端末ごとに一意になる）
        const char* mqttClientId = nullptr;
        uint16_t mqttKeepAliveSec = 60;
        unsigned long mqttConnackTimeoutMs = 10000;
    };

    explicit LteModule(WioCellular& wio) : wio_(wio) {}

    /// I/O を初期化する。スケジューラ開始前の setup() で 1 回だけ呼ぶ。
    void init();
    void init(const Config& config);

    /// モジュールの起動から送信できる状態まで（MQTT なら CONNACK を受けるまで）。
    /// タスク内から呼ぶ（vTaskDelay を使う）。失敗したら false。リトライ間隔は呼び出し側が決める。
    bool connect();

    /// 1 レコードを送る（UDP なら 1 データグラム、MQTT なら 1 PUBLISH）。
    /// 失敗したら接続を閉じて未接続扱いにする。
    bool send(const uint8_t* data, size_t len);
    bool send(const char* str);

    /// 送信が途切れている間の接続維持。MQTT では keep alive の半分以上何も送っていなければ
    /// PINGREQ を送り、届いている応答を読み捨てる。UDP では何もしない。
    /// 失敗したら接続を閉じて false。
    bool maintain();

    bool isConnected() const { return connectId_ >= 0; }

private:
    bool bringUpModem();
    bool openUdp();
    bool openMqtt();
    bool sendRaw(const uint8_t* data, size_t len);
    void drainReceive();
    void closeSocket();

    WioCellular& wio_;
    Config config_;
    bool modemReady_ = false;  // TurnOnOrReset + Activate 済み
    int connectId_ = -1;
    unsigned long lastTxMs_ = 0;  // MQTT: 最後に何かを送った時刻（keep alive 用）

    static constexpr size_t IMSI_SIZE = 16;  // 15 桁 + 終端
    char imsi_[IMSI_SIZE] = {};

    // MQTT パケットの組み立て用。PUBLISH = 固定ヘッダ(最大 3) + トピック長(2) + トピック + ペイロード
    static constexpr size_t MQTT_BUFFER_SIZE = 256;
    uint8_t mqttBuffer_[MQTT_BUFFER_SIZE];
};
