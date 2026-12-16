# Wio LTE (SeeedJP:stm32) 用のビルド / 書き込み / シリアルモニター
#
#   make            ビルドのみ
#   make upload     ビルドして DFU で書き込む（先に BOOT を押しながら RST で DFU モードにする）
#   make monitor    シリアルモニターを開く（書き込み後、BOOT を押さずに RST してから）
#   make clean      ビルド成果物を削除
#
# sketch.yaml にはビルドフラグを書けない（arduino-cli 1.5.1 は未知のキーを黙って無視する）ので、
# 必要なフラグはここで渡す。

PROFILE    ?= wio_lte_jp
BUILD_DIR  ?= build
PORT       ?= /dev/ttyACM0
BAUDRATE   ?= 115200

# USB CDC のコア (usbd_cdc.c) は USB 割り込みの中で malloc を呼ぶ。
# STM32duino FreeRTOS の heap_useNewlib_ST は既定では ISR 内の malloc を configASSERT で止める
# （割り込み禁止 + 無限ループ）ため、PC が USB 設定要求を送った瞬間にボードが固まり、
# /dev/ttyACM0 が作られない。MALLOCS_INSIDE_ISRs で ISR からも安全なロックに切り替える。
BUILD_PROPERTIES := --build-property "compiler.c.extra_flags=-DMALLOCS_INSIDE_ISRs"

BIN := $(BUILD_DIR)/telemetry.ino.bin

.PHONY: all build upload monitor clean

all: build

build:
	arduino-cli compile --profile $(PROFILE) --build-path "$(BUILD_DIR)" $(BUILD_PROPERTIES) .

upload: build
	dfu-util -d 0483:df11 -a 0 -s 0x08000000:leave -D "$(BIN)"

monitor:
	arduino-cli monitor -p $(PORT) --config baudrate=$(BAUDRATE)

clean:
	rm -rf -- "$(BUILD_DIR)"
