#include <WioLTEforArduino.h>
#include <STM32FreeRTOS.h>

#define LED_VALUE       (10)

#define INTERVAL        (60000)
#define RECEIVE_TIMEOUT (10000)

WioCellular Wio;

////////////////////////////////////////////////////////////////////////////////////////
// setup
// loop

void setup() {
  delay(1000);
  SerialUSB.begin(115200);

  SerialUSB.println("");
  SerialUSB.println("--- START ---------------------------------------------------");

  SerialUSB.println("### I/O Initialize.");
  Wio.Init();

  Wio.SetDelayFunction([](int milliseconds) {
    vTaskDelay(pdMS_TO_TICKS(milliseconds));
  });
  Wio.SetDoWorkInWaitForAvailableFunction([]() {
  });

  SerialUSB.println("### Start tasks.");
  xTaskCreate(LedTask     , nullptr, 8192 / 4, nullptr, 2, nullptr);
  xTaskCreate(CellularTask, nullptr, 8192 / 4, nullptr, 1, nullptr);

  SerialUSB.println("### Setup completed.");
  vTaskStartScheduler();
  for (;;) __asm__("wfi");
}

void loop() {
}

////////////////////////////////////////////////////////////////////////////////////////
// LedTask

void LedTask(void* arg) {
  int hue = 0;
  
  while (true) {
    int r;
    int g;
    int b;
    
    if (hue < 60) {
      r = LED_VALUE;
      g = hue * LED_VALUE / 60;
      b = 0;
    }
    else if (hue < 120) {
      r = (120 - hue) * LED_VALUE / 60;
      g = LED_VALUE;
      b = 0;
    }
    else if (hue < 180) {
      r = 0;
      g = LED_VALUE;
      b = (hue - 120) * LED_VALUE / 60;
    }
    else if (hue < 240) {
      r = 0;
      g = (240 - hue) * LED_VALUE / 60;
      b = LED_VALUE;
    }
    else if (hue < 300) {
      r = (hue - 240) * LED_VALUE / 60;
      g = 0;
      b = LED_VALUE;
    }
    else {
      r = LED_VALUE;
      g = 0;
      b = (360 - hue) * LED_VALUE / 60;
    }
    
    Wio.LedSetRGB(r, g, b);
  
    hue += 10;
    if (hue >= 360) hue = 0;
    
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

////////////////////////////////////////////////////////////////////////////////////////
// CellularTask

void CellularTask(void* arg) {
  SerialUSB.println("### Power supply ON.");
  Wio.PowerSupplyCellular(true);
  delay(500);

  SerialUSB.println("### Turn on or reset.");
  if (!Wio.TurnOnOrReset()) {
    SerialUSB.println("### ERROR! ###");
    vTaskDelete(nullptr);
  }

  SerialUSB.println("### Connecting to \"soracom.io\".");
  if (!Wio.Activate("soracom.io", "sora", "sora")) {
    SerialUSB.println("### ERROR! ###");
    vTaskDelete(nullptr);
  }

  while (true) {
    int connectId = -1;
    
    char data[100];
    snprintf(data, sizeof(data), "{\"uptime\":%lu}", millis() / 1000);
  
    SerialUSB.println("### Open.");
    connectId = Wio.SocketOpen("harvest.soracom.io", 8514, WIOLTE_UDP);
    if (connectId < 0) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
  
    SerialUSB.println("### Send.");
    SerialUSB.print("Send:");
    SerialUSB.print(data);
    SerialUSB.println();
    if (!Wio.SocketSend(connectId, data)) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
  
    SerialUSB.println("### Receive.");
    int length;
    length = Wio.SocketReceive(connectId, data, sizeof (data), RECEIVE_TIMEOUT);
    if (length < 0) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
    if (length == 0) {
      SerialUSB.println("### RECEIVE TIMEOUT! ###");
      goto err;
    }
    SerialUSB.print("Receive:");
    SerialUSB.print(data);
    SerialUSB.println("");
  
err:
    if (connectId >= 0) {
      SerialUSB.println("### Close.");
      if (!Wio.SocketClose(connectId)) {
        SerialUSB.println("### ERROR! ###");
        goto err;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(INTERVAL));
  }
}

////////////////////////////////////////////////////////////////////////////////////////