#pragma once
#include <cstddef>
#include <cstdint>
#include <WioLTEforArduino.h>

// Wio LTE のセルラー接続（電源投入 → モジュール起動 → PDP 接続 → UDP ソケット）をまとめたクラス。
//
// 使い方:
//   setup()        : lte.init()      … I/O 初期化と FreeRTOS 用 delay 関数の登録（スケジューラ開始前）
//   CellularTask() : lte.connect()   … モジュール起動から UDP ソケットを開くまで（数十秒かかる）
//                    lte.send(...)   … 開いたままのソケットで送信
//
// send() が失敗するとソケットを閉じて未接続扱いにするので、呼び出し側は
// isConnected() が false なら connect() をやり直す。
class LteModule {
public:
    struct Config {
        const char* apn = "soracom.io";
        const char* user = "sora";
        const char* password = "sora";
        const char* host = "harvest.soracom.io";
        int port = 8514;
    };

    explicit LteModule(WioCellular& wio) : wio_(wio) {}

    /// I/O を初期化する。スケジューラ開始前の setup() で 1 回だけ呼ぶ。
    void init();
    void init(const Config& config);

    /// モジュールの起動から UDP ソケットを開くまで。タスク内から呼ぶ（vTaskDelay を使う）。
    /// 失敗したら false。リトライ間隔は呼び出し側が決める。
    bool connect();

    /// UDP で送信する。失敗したらソケットを閉じて未接続扱いにする。
    bool send(const uint8_t* data, size_t len);
    bool send(const char* str);

    bool isConnected() const { return connectId_ >= 0; }

private:
    void closeSocket();

    WioCellular& wio_;
    Config config_;
    bool modemReady_ = false;  // TurnOnOrReset + Activate 済み
    int connectId_ = -1;
};
