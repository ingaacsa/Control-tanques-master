#include <ESP8266WiFi.h>
#include <EEPROM.h>
#include <espnow.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266httpUpdate.h>
#include "config.h"

const int ledPin = D8;

const String FIRMWARE_BASE_URL = "https://github.com/ingaacsa/Control-tanques-master/releases/download/v1.2/firmware_v1.2.bin";

unsigned long lastDebugTime = 0;  // Variable global para controlar el tiempo
constexpr float DENSIDAD_ACEITE = 0.92f;

// ===== CONFIG TELEGRAM =====
#define BOT_TOKEN "8372985013:AAGTuJ3XM4vGPmIPVjhbhgSS-na3fxeYu4I"
#define CHAT_ID   "7016939249"

// ==== Comandos ESP-NOW ====
enum EspNowCmdType : uint8_t {
  CMD_NONE = 0,
  CMD_TARA = 1,
  CMD_CALIB = 2,
  CMD_OTA = 3
};

struct EspNowCmd {
  EspNowCmdType cmd;
  float param;
};

// ==== Configuración de tanques y relés ====
#define MAX_TANQUES 4
const uint8_t relePins[MAX_TANQUES] = {D4, D5, D6, D7}; // Modifica según tus pines reales

struct TanqueConfig {
  uint8_t mac[6]= {0xF4, 0xCF, 0xA2, 0x42, 0xCC, 0x7F};
  float longitud;     // mm
  float diametro;     // mm
  float pesoActual;   // g (recibido por ESP-NOW)
  float pesoTotal;      // <-- NUEVO: peso en el aire (g)
  float nivelPct;     // % calculado
  uint8_t relePin;    // pin de relé
  uint8_t estadoRele; // 0=off, 1=on
  float evOnPct;      // % para activar relé
  float evOffPct;     // % para desactivar relé
  unsigned long lastUpdate; // millis del último dato recibido
};
TanqueConfig tanques[MAX_TANQUES];

const float LONGITUD_DEFAULT = 450;         // mm
const float DIAMETRO_DEFAULT = 40.2;        // mm
const float PESO_DEFAULT = 970; //mm
const float EVON_DEFAULT = 15;
const float EVOFF_DEFAULT = 55;
const unsigned long MAX_TANQUE_TIMEOUT = 15000; // ms

// =============== TELEGRAM BOT ===============
WiFiClientSecure client;
UniversalTelegramBot bot(BOT_TOKEN, client);
unsigned long bot_lasttime = 0;
const unsigned long BOT_INTERVAL = 10000;

// =============== ESP-NOW ===================
void onEspNowRecv(uint8_t *mac, uint8_t *data, uint8_t len);

// ============== EEPROM =====================
void cargarConfig();
void guardarConfig();

// ============ UTILS =============
String macToString(const uint8_t* mac);
int findTanqueByNombre(const String& nombre);
void enviarComandoEspNow(uint8_t tanqueIdx, uint8_t cmd, float param);

// ============ SETUP =============
void setupTanques();
void setupReles();


void setup() {
  pinMode(ledPin, OUTPUT);
 digitalWrite(ledPin, HIGH);
  
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);
  
  // 1. Primero inicializar ESP-NOW (siempre activo)
  wifi_set_channel(1); // Canal por defecto inicial
  if (esp_now_init() != 0) {
    Serial.println("Error inicializando ESP-NOW. Reintentando...");
    delay(1000);
    esp_now_init(); // Reintento simple sin reiniciar
  }
  esp_now_set_self_role(ESP_NOW_ROLE_CONTROLLER);
  
  // 2. Configuración básica
  setupTanques();
  setupReles();
  cargarConfig();
  
  // 3. Conexión WiFi en segundo plano
  WiFi.begin(ssid, password);
  Serial.println("Intentando conectar a WiFi en segundo plano...");

  // 4. Configurar peers con canal inicial
  for (int i = 0; i < MAX_TANQUES; i++) {
    if (tanques[i].mac[0] != 0) {
      esp_now_add_peer(tanques[i].mac, ESP_NOW_ROLE_SLAVE, 1, NULL, 0);
    }
  }
  
  esp_now_register_recv_cb(onEspNowRecv);
  client.setInsecure();
}



void loop() {
  static unsigned long lastWifiCheck = 0;
  static int wifiChannel = 1;

  // 1. Verificar timeout de comunicación ESP-NOW (cada 1 segundo)
  static unsigned long lastCommCheck = 0;
  if (millis() - lastCommCheck > 1000) {
    lastCommCheck = millis();
    for (int i = 0; i < MAX_TANQUES; i++) {
      if (tanques[i].mac[0] != 0) {
        // Si no hay comunicación en los últimos 5 segundos, desactivar relé
        if (millis() - tanques[i].lastUpdate > 5000) { // 5 segundos
          digitalWrite(relePins[i], HIGH); // Apagar relé (HIGH = desactivado en tu lógica)
          tanques[i].estadoRele = 0;
          if (i == 0) digitalWrite(ledPin, HIGH); // Ejemplo: LED para TQP1
          Serial.printf("[EMERGENCIA] Comunicación perdida con TQP%d. Relé desactivado.\n", i + 1);
        }
      }
    }
  }

  
  // 1. Gestionar reconexión WiFi periódica
  if (millis() - lastWifiCheck > 30000) {
    lastWifiCheck = millis();
    
    if (WiFi.status() == WL_CONNECTED) {
      // Actualizar canal si es necesario
      int newChannel = WiFi.channel();
      if (newChannel != wifiChannel) {
        wifiChannel = newChannel;
        wifi_set_channel(wifiChannel);
        Serial.println("Actualizado canal ESP-NOW a: " + String(wifiChannel));
        
        // Reconfigurar peers con nuevo canal
        for (int i = 0; i < MAX_TANQUES; i++) {
          if (tanques[i].mac[0] != 0) {
            esp_now_del_peer(tanques[i].mac);
            esp_now_add_peer(tanques[i].mac, ESP_NOW_ROLE_SLAVE, wifiChannel, NULL, 0);
          }
        }
      }
    }
    else {
      Serial.println("WiFi no conectado. Operando solo con ESP-NOW");
    }
  }

  // 2. Telegram solo si hay WiFi
  if (WiFi.status() == WL_CONNECTED && millis() - bot_lasttime > BOT_INTERVAL) {
    int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    while(numNewMessages) {
      handleTelegramMessages(numNewMessages);
      numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    }
    bot_lasttime = millis();
  }

  // 3. Control principal (siempre activo con o sin WiFi)
  for (int i = 0; i < MAX_TANQUES; i++) {
    if (tanques[i].mac[0] != 0) {
      // Actualizar estado si tenemos datos recientes
      if (millis() - tanques[i].lastUpdate < MAX_TANQUE_TIMEOUT) {
        actualizarNivelTanque(i);
        controlarRele(i);
      }
    }
  }
  
  delay(10);
}

// =========== TELEGRAM HANDLER ===========
void handleTelegramMessages(int numNewMessages) {
  for (int i = 0; i < numNewMessages; i++) {
    String text = bot.messages[i].text;
    String from = bot.messages[i].from_id;
    text.trim();

    // Comandos por tanque: ejemplo /tara tqp1, /cal 970 tqp1, /ota tqp1
    if (text.startsWith("/tara ")) {
      String nombre = text.substring(6); nombre.trim();
      int idx = findTanqueByNombre(nombre);
      if (idx >= 0) {
        enviarComandoEspNow(idx, CMD_TARA, 0);
        bot.sendMessage(CHAT_ID, "Tara enviada al esclavo " + nombre, "");
      }
    } else if (text.startsWith("/cal ")) {
      int space1 = text.indexOf(' ', 5);
      if (space1 > 0) {
        float valor = text.substring(5, space1).toFloat();
        String nombre = text.substring(space1 + 1); nombre.trim();
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
          enviarComandoEspNow(idx, CMD_CALIB, valor);
          bot.sendMessage(CHAT_ID, "Calibración enviada al esclavo " + nombre + " con valor " + String(valor), "");
        }
      }
    } else if (text.startsWith("/ota ")) {
      String nombre = text.substring(5); nombre.trim();
      int idx = findTanqueByNombre(nombre);
      if (idx >= 0) {
        enviarComandoEspNow(idx, CMD_OTA, 0);
        bot.sendMessage(CHAT_ID, "Comando OTA enviado al esclavo " + nombre, "");
      }
    } else if (text.startsWith("/mac ")) { // /mac tqp1 AA:BB:CC:DD:EE:FF
      int sp1 = text.indexOf(' ', 5);
      if (sp1 > 0) {
        String nombre = text.substring(5, sp1);
        String macstr = text.substring(sp1 + 1); macstr.trim();
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0 && sscanf(macstr.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
          &tanques[idx].mac[0], &tanques[idx].mac[1], &tanques[idx].mac[2],
          &tanques[idx].mac[3], &tanques[idx].mac[4], &tanques[idx].mac[5]) == 6) {
          guardarConfig();
          bot.sendMessage(CHAT_ID, "MAC configurada para " + nombre + ": " + macstr, "");
        }
      }
    } else if (text.startsWith("/long ")) { // /long tqp1 450
      int sp1 = text.indexOf(' ', 6);
      if (sp1 > 0) {
        String nombre = text.substring(6, sp1);
        float val = text.substring(sp1 + 1).toFloat();
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
          tanques[idx].longitud = val;
          guardarConfig();
          bot.sendMessage(CHAT_ID, "Longitud flotante configurada para " + nombre + ": " + String(val) + " mm", "");
        }
      }
    } else if (text.startsWith("/diam ")) { // /diam tqp1 402
      int sp1 = text.indexOf(' ', 6);
      if (sp1 > 0) {
        String nombre = text.substring(6, sp1);
        float val = text.substring(sp1 + 1).toFloat() / 10.0;
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
          tanques[idx].diametro = val;
          guardarConfig();
          bot.sendMessage(CHAT_ID, "Diámetro flotante configurado para " + nombre + ": " + String(val,1) + " mm", "");
        }
      }
    } else if (text.startsWith("/evOn ")) { // /evOn tqp1 15
      int sp1 = text.indexOf(' ', 6);
      if (sp1 > 0) {
        String nombre = text.substring(6, sp1);
        float val = text.substring(sp1 + 1).toFloat();
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
          tanques[idx].evOnPct = val;
          guardarConfig();
          bot.sendMessage(CHAT_ID, "Setpoint ON para " + nombre + ": " + String(val) + "%", "");
        }
      }
    } else if (text.startsWith("/evOff ")) { // /evOff tqp1 55
      int sp1 = text.indexOf(' ', 7);
      if (sp1 > 0) {
        String nombre = text.substring(7, sp1);
        float val = text.substring(sp1 + 1).toFloat();
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
          tanques[idx].evOffPct = val;
          guardarConfig();
          bot.sendMessage(CHAT_ID, "Setpoint OFF para " + nombre + ": " + String(val) + "%", "");
        }
      }
    } else if (text.startsWith("/nivel ")) { // /nivel tqp1
      String nombre = text.substring(7); nombre.trim();
      int idx = findTanqueByNombre(nombre);
      if (idx >= 0) {
        actualizarNivelTanque(idx);
        if (tanques[idx].mac[0] != 0 && (millis() - tanques[idx].lastUpdate) < MAX_TANQUE_TIMEOUT) {
           Serial.printf(
    "\n[TQP%d] CÁLCULO DE NIVEL:\n"
    "  Diámetro=%.2fmm (%.2fcm)\n"
    "  Longitud=%.2fmm (%.2fcm)\n"
    "  Volumen=%.2fcm³\n"
    "  EmpujeMáximo=%.2fg\n"
    "  PesoTotal=%.2fg\n"
    "  PesoActual=%.2fg\n"
    "  PesoEnLíquido=%.2fg\n"
    "  Nivel=%.1f%%\n",
    idx + 1,
    tanques[idx].diametro, 
    tanques[idx].longitud, 
    tanques[idx].pesoTotal,
    tanques[idx].pesoActual,
    tanques[idx].nivelPct  );
          bot.sendMessage(CHAT_ID, "Nivel de " + nombre + ": " + String(tanques[idx].nivelPct,1) + "%" + "Peso de " + nombre + ": " + String(tanques[idx].pesoActual,1) + " g", "");
        } else {
          bot.sendMessage(CHAT_ID, "Tanque " + nombre + " no activo. Último valor: " + String(tanques[idx].nivelPct,1) + "%", "");
        }
      }
    } else if (text.startsWith("/peso ")) { // /peso tqp1
      String nombre = text.substring(6); nombre.trim();
      int idx = findTanqueByNombre(nombre);
      if (idx >= 0) {
        if (tanques[idx].mac[0] != 0 && (millis() - tanques[idx].lastUpdate) < MAX_TANQUE_TIMEOUT) {
          bot.sendMessage(CHAT_ID, "Peso de " + nombre + ": " + String(tanques[idx].pesoActual,1) + " g", "");
        } else {
          bot.sendMessage(CHAT_ID, "Tanque " + nombre + " no activo. Último valor: " + String(tanques[idx].pesoActual,1) + " g", "");
        }
      }
    } else if (text.startsWith("/pesa ")) { // /pesa tqp1 970
  int sp1 = text.indexOf(' ', 6);
  if (sp1 > 0) {
    String nombre = text.substring(6, sp1);
    float val = text.substring(sp1 + 1).toFloat();
    int idx = findTanqueByNombre(nombre);
    if (idx >= 0) {
      tanques[idx].pesoTotal = val;
      guardarConfig();
      bot.sendMessage(CHAT_ID, "Peso total configurado para " + nombre + ": " + String(val,1) + " g", "");
    }
  }
} else if (text.startsWith("/update ")) {
    int spacePos = text.indexOf(' ', 12);
    if (spacePos > 0) {
        String nombre = text.substring(12, spacePos);
        String version = text.substring(spacePos + 1);
        int idx = findTanqueByNombre(nombre);
        if (idx >= 0) {
            bot.sendMessage(CHAT_ID, "Iniciando actualización OTA para " + nombre + " a versión " + version, "");
            actualizarFirmwareOTA(version);
        }
    }
} else if (text == "/version") {
    bot.sendMessage(CHAT_ID, "Versión actual del controlador: " + String(VERSION), "");
}
  }
}

// =========== ESP-NOW HANDLER ===========
void onEspNowRecv(uint8_t *mac, uint8_t *data, uint8_t len) {
  if (len != sizeof(float)) return;
  float peso;
  memcpy(&peso, data, sizeof(float));
  for (int i = 0; i < MAX_TANQUES; i++) {
    if (memcmp(mac, tanques[i].mac, 6) == 0) {
      tanques[i].pesoActual = peso;
      tanques[i].lastUpdate = millis();
      actualizarNivelTanque(i);
      return;
    }
  }
}


// =========== NIVEL Y CONTROL RELE ===========
void actualizarNivelTanque(uint8_t idx) {
  static unsigned long tdebug = millis() + 10000;
  // 1. Calcular volumen total de la pesa (cilindro) en cm³
  float radio_cm = tanques[idx].diametro / 20.0; // Convertir diámetro (mm) a radio (cm)
  float longitud_cm = tanques[idx].longitud / 10.0; // Longitud en cm
  float volTotal = PI * pow(radio_cm, 2) * longitud_cm;

  // 2. Calcular empuje máximo (pesa totalmente sumergida)
  float empujeMax = volTotal * DENSIDAD_ACEITE; // g

  // 3. Validar datos críticos
  if (tanques[idx].pesoTotal <= 0 || isnan(tanques[idx].pesoActual)) {
    tanques[idx].nivelPct = 0;
    if (millis() > tdebug) {
      Serial.printf("[TQP%d] Error: pesoTotal=%.2fg, pesoActual=%.2fg\n", idx+1, tanques[idx].pesoTotal, tanques[idx].pesoActual);
    tdebug = millis() + 10000;    
    };
    return;
  }

  // 4. Calcular nivel (corregido)
  float pesoEnAire = tanques[idx].pesoTotal; // Peso máximo (nivel mínimo)
  float pesoEnLiquido = pesoEnAire - empujeMax; // Peso mínimo (nivel máximo)

  // Mapeo invertido: pesoActual bajo -> nivel alto, y viceversa
  float pct = 100.0 * (pesoEnAire - tanques[idx].pesoActual) / (pesoEnAire - pesoEnLiquido);

  // Asegurar rango 0-100%
  tanques[idx].nivelPct = constrain(pct, 0, 100);

  // 5. Debug
  if (millis() > tdebug) {  
    Serial.printf(
      "[TQP%d] PesoAire=%.2fg, PesoLiquido=%.2fg, PesoActual=%.2fg -> Nivel=%.1f%%\n",
      idx+1, pesoEnAire, pesoEnLiquido, tanques[idx].pesoActual, tanques[idx].nivelPct
    );
    tdebug = millis() + 10000;
  };
}

void controlarRele(uint8_t idx) {
  
  // Si no hay comunicación reciente, forzar desactivación
  if (millis() - tanques[idx].lastUpdate > 5000) {
    digitalWrite(relePins[idx], HIGH);
    tanques[idx].estadoRele = 0;
    if (idx == 0) digitalWrite(ledPin, HIGH);
    return; // Salir sin ejecutar lógica normal
  }

  // Condición para ACTIVAR (ON)
  if (tanques[idx].nivelPct <= tanques[idx].evOnPct && tanques[idx].estadoRele == 0) {
    //if (idx == 0) digitalWrite(ledPin, LOW);
    digitalWrite(relePins[idx], LOW);
    tanques[idx].estadoRele = 1;
  }

  // Condición para DESACTIVAR (OFF)
  if (tanques[idx].nivelPct >= tanques[idx].evOffPct && tanques[idx].estadoRele == 1) {
    //if (idx == 0) digitalWrite(ledPin, HIGH);
    digitalWrite(relePins[idx], HIGH);
    tanques[idx].estadoRele = 0;
  }
}


// =========== CONFIGURACION EEPROM ===========
void setupTanques() {
  for (int i = 0; i < MAX_TANQUES; i++) {
    // Valores por defecto para TODOS los tanques
    tanques[i].diametro = DIAMETRO_DEFAULT;    // 40.2 mm
    tanques[i].longitud = LONGITUD_DEFAULT;     // 450 mm
    tanques[i].pesoTotal = PESO_DEFAULT;        // 970 g
    tanques[i].pesoActual = 0;                  // Inicialmente 0
    tanques[i].nivelPct = 0;
    tanques[i].relePin = relePins[i];
    tanques[i].estadoRele = 0;
    tanques[i].evOnPct = EVON_DEFAULT;
    tanques[i].evOffPct = EVOFF_DEFAULT;
    tanques[i].lastUpdate = 0;

    // MAC por defecto solo para TQP1 (opcional)
    if (i == 0) {
      uint8_t macDefault[6] = {0xF4, 0xCF, 0xA2, 0x42, 0xCC, 0x7F};
      memcpy(tanques[i].mac, macDefault, 6);
    } else {
      memset(tanques[i].mac, 0, 6); // MAC vacía para otros tanques
    }
  }
}

void setupReles() {
  for (int i = 0; i < MAX_TANQUES; i++) {
    pinMode(relePins[i], OUTPUT);
    digitalWrite(relePins[i], HIGH);
  }
}

void cargarConfig() {
  EEPROM.begin(512);
  EEPROM.get(0, tanques);

  for (int i = 0; i < MAX_TANQUES; i++) {
    // Si algún campo crítico es inválido, asigna valores por defecto
    if (isnan(tanques[i].diametro)) tanques[i].diametro = DIAMETRO_DEFAULT;
    if (isnan(tanques[i].longitud)) tanques[i].longitud = LONGITUD_DEFAULT;
    if (isnan(tanques[i].pesoTotal)) tanques[i].pesoTotal = PESO_DEFAULT;
  }
  EEPROM.commit();
}

void guardarConfig() {
  EEPROM.put(0, tanques);
  EEPROM.commit();
}

int findTanqueByNombre(const String& nombre) {
  if (nombre == "tqp1") return 0;
  if (nombre == "tqp2") return 1;
  if (nombre == "tqp3") return 2;
  if (nombre == "tqp4") return 3;
  return -1;
}

// =========== COMANDO ESP-NOW ===========
void enviarComandoEspNow(uint8_t tanqueIdx, uint8_t cmd, float param) {
  EspNowCmd c;
  c.cmd = (EspNowCmdType)cmd;
  c.param = param;
  esp_now_send(tanques[tanqueIdx].mac, (uint8_t*)&c, sizeof(EspNowCmd));
}

String macToString(const uint8_t* mac) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}


void actualizarFirmwareOTA(String version) {
    WiFiClientSecure client;
    client.setInsecure(); // Omitir verificación SSL (precaución)
    
    String firmwareURL = FIRMWARE_BASE_URL;
    firmwareURL += "v" + version;
    firmwareURL += "/firmware_v" + version + ".bin";
    
    Serial.println("URL de actualización: " + firmwareURL);

    ESPhttpUpdate.onProgress([](int progress, int total) {
        Serial.printf("Progreso: %d%%\r", (progress * 100) / total);
    });

    t_httpUpdate_return ret = ESPhttpUpdate.update(
        client,
        firmwareURL
    );

    switch (ret) {
        case HTTP_UPDATE_FAILED:
            Serial.printf("Error (%d): %s\n", 
                ESPhttpUpdate.getLastError(), 
                ESPhttpUpdate.getLastErrorString().c_str());
            bot.sendMessage(CHAT_ID, "Actualización fallida: " + ESPhttpUpdate.getLastErrorString(), "");
            break;
            
        case HTTP_UPDATE_NO_UPDATES:
            Serial.println("Ya en versión actual");
            bot.sendMessage(CHAT_ID, "Ya tienes la última versión", "");
            break;
            
        case HTTP_UPDATE_OK:
            Serial.println("Actualización completada! Reiniciando...");
            bot.sendMessage(CHAT_ID, "¡Actualización exitosa! Reiniciando dispositivo...", "");
            delay(3000);
            ESP.restart();
            break;
    }
}
