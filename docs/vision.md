# BLE Edge Keychain – ESP32 Personal Gateway

> BTAGE is a distributed Bluetooth Low Energy edge network that makes nearby BLE
> devices remotely accessible over the Internet through portable, battery-powered
> ESP32 gateways.

## 1. Visione del progetto

Realizzare un dispositivo tascabile, delle dimensioni di un piccolo portachiavi o di
una chiavetta USB, basato su ESP32, alimentato a batteria e dotato di connettività
Bluetooth Low Energy e Wi-Fi.

Il dispositivo funge da **personal edge gateway**: rende accessibili attraverso
Internet dispositivi BLE che normalmente richiederebbero uno smartphone nelle
immediate vicinanze.

Il primo caso d'uso riguarda i braccialetti smart economici (ID115, ID115U, LT716),
ma l'architettura non deve essere vincolata a questi prodotti.

Il dispositivo non deve avere necessariamente display, pulsanti o interfacce
complesse: è concepito principalmente come un servizio di rete portatile.

## 2. Architettura generale

Il gateway apre autonomamente una connessione verso un server remoto, senza esporre
porte, configurare il NAT o disporre di un IP pubblico. Qualunque applicazione
autorizzata può inviare comandi al gateway, che li traduce in operazioni Bluetooth
sui dispositivi fisicamente raggiungibili.

## 3. Identità: BTAGE Personal Edge

| Livello      | Responsabilità                                       |
| ------------ | ---------------------------------------------------- |
| BTAGE Device | Braccialetti e altri dispositivi BLE                 |
| BTAGE Edge   | Gateway Bluetooth/Wi-Fi basati su ESP32              |
| BTAGE Core   | Coordinamento dei gateway e registro dei dispositivi |
| BTAGE API    | Accesso remoto alle funzionalità dei dispositivi     |

Un dispositivo è *online* quando almeno un nodo edge è in grado di raggiungerlo.
Non è una rete Bluetooth Mesh: roaming e instradamento avvengono a livello
applicativo, attraverso il server centrale.

## 4. Hardware

- **Seeed Studio XIAO ESP32-C3** — candidato principale per il dispositivo
  definitivo (~21 × 17,5 mm, Wi-Fi 2,4 GHz, BLE, USB-C, ricarica LiPo integrata,
  antenna esterna).
- **M5Stack Cardputer ADV** — alternativa già assemblata per la prototipazione
  (batteria, involucro, display, tastiera): utile per sviluppo e diagnostica.
- **Involucro da power bank** — riuso di involucro e batteria protetta di un piccolo
  power bank, sostituendone l'elettronica.

Formato ideale: dongle USB corto con anello per il portachiavi. L'hardware è
intercambiabile: la codebase non deve dipendere da una singola scheda ESP32.

## 5. Alimentazione e autonomia

| Batteria  | Formato indicativo            |
| --------- | ----------------------------- |
| 300 mAh   | Mini portachiavi              |
| 500 mAh   | Dongle compatto               |
| 1.000 mAh | Portachiavi tradizionale      |
| 2.000 mAh | Piccolo dispositivo tascabile |
| 5.000 mAh | Power bank modificato         |

Stima teorica: autonomia = capacità × 0,85 / consumo medio.
Con un consumo ipotetico di 35 mA, 1.000 mAh ≈ 24 h.

Il firmware deve prevedere Wi-Fi power saving, scansione BLE intermittente,
riduzione delle connessioni superflue, heartbeat configurabile, gestione delle
riconnessioni e modalità di risparmio energetico. Il deep sleep non può essere usato
indiscriminatamente, perché renderebbe il gateway irraggiungibile.

I consumi reali vanno misurati sul prototipo.

## 6. Stack tecnologico del firmware

| Componente                 | Tecnologia     |
| -------------------------- | -------------- |
| Microcontrollore           | ESP32-C3       |
| Framework                  | ESP-IDF        |
| Linguaggio                 | C/C++          |
| Bluetooth                  | NimBLE         |
| Comunicazione remota       | MQTT over TLS  |
| Concorrenza                | FreeRTOS       |
| Configurazione persistente | NVS            |
| Serializzazione iniziale   | JSON           |
| Aggiornamenti              | ESP-IDF OTA    |
| Build system               | CMake / idf.py |
| CI/CD                      | GitHub Actions |

Niente ecosistema Arduino. Obiettivo: firmware leggero, modulare, riproducibile.

## 7. Funzionalità del firmware

### Wi-Fi Manager

- Elenco persistente di reti conosciute, connessione automatica alla migliore.
- Passaggio tra casa, ufficio, hotspot dello smartphone, ecc.
- Senza Internet, il BLE continua a funzionare e gli eventi vengono accodati.
- Configurazione iniziale via access point con captive portal o seriale USB.

### BLE Manager

Scansione, ricezione advertising, identificazione dispositivi conosciuti,
connessione/disconnessione, discovery GATT, lettura, scrittura, notifiche,
connessioni multiple (entro i limiti hardware), pairing e bonding.

Il gateway fornisce **primitive Bluetooth generiche**, non la logica applicativa
dei braccialetti.

## 8. Principio fondamentale: Remote BLE

```
Application
    |
Remote BLE API
    |
BTAGE Core
    |
MQTT
    |
ESP32 Edge
    |
NimBLE
    |
BLE Device
```

La logica specifica di ogni braccialetto vive lato server come driver software:
nuovi dispositivi si supportano senza ricompilare il firmware.

## 9. Protocollo MQTT

```
btage/edges/{edge_id}/status
btage/edges/{edge_id}/heartbeat
btage/edges/{edge_id}/telemetry
btage/edges/{edge_id}/commands
btage/edges/{edge_id}/responses
btage/edges/{edge_id}/events
btage/edges/{edge_id}/devices
btage/edges/{edge_id}/ota
```

Comando:

```json
{
  "id": "req-0001",
  "operation": "ble.connect",
  "params": { "address": "AA:BB:CC:DD:EE:FF", "address_type": "public" }
}
```

Risposta:

```json
{ "id": "req-0001", "status": "ok", "result": { "connection_id": 1 } }
```

Scrittura GATT (payload dimostrativo):

```json
{
  "id": "req-0002",
  "operation": "ble.write",
  "params": {
    "connection_id": 1,
    "service_uuid": "fff0",
    "characteristic_uuid": "fff1",
    "encoding": "hex",
    "value": "01020304"
  }
}
```

| Operazione        | Funzione                         |
| ----------------- | -------------------------------- |
| `ble.scan.start`  | Avvia scansione                  |
| `ble.scan.stop`   | Interrompe scansione             |
| `ble.connect`     | Connette un dispositivo          |
| `ble.disconnect`  | Disconnette                      |
| `ble.discover`    | Elenca servizi e caratteristiche |
| `ble.read`        | Legge una caratteristica         |
| `ble.write`       | Scrive una caratteristica        |
| `ble.subscribe`   | Abilita notifiche                |
| `ble.unsubscribe` | Disabilita notifiche             |
| `edge.info`       | Informazioni sul gateway         |
| `edge.config`     | Configurazione remota            |
| `edge.reboot`     | Riavvio                          |
| `edge.ota`        | Aggiornamento firmware           |

Ogni richiesta ha un ID di correlazione, un timeout e una risposta strutturata.
I comandi duplicati non devono ripetere l'operazione (idempotenza).

## 10. Roaming dei dispositivi

Un dispositivo non è legato a un gateway: possono coesistere edge in casa, in
ufficio e nel portachiavi. Il core mantiene una mappa dinamica di raggiungibilità:

```json
{
  "device_id": "wristband-001",
  "online": true,
  "active_edge": "keychain-001",
  "reachable_via": [
    { "edge_id": "keychain-001", "rssi": -48 },
    { "edge_id": "home-001", "rssi": -82 }
  ]
}
```

Il core sceglie il gateway in base a RSSI, disponibilità, connessioni attive e
stabilità. Serve un **leasing delle connessioni** per evitare che più gateway
controllino lo stesso dispositivo. L'identità logica del dispositivo è indipendente
dal MAC (indirizzi privati variabili).

## 11. API applicative

```
GET  /api/v1/edges
GET  /api/v1/devices
GET  /api/v1/devices/{id}
POST /api/v1/devices/{id}/connect
POST /api/v1/devices/{id}/disconnect
POST /api/v1/devices/{id}/read
POST /api/v1/devices/{id}/write
POST /api/v1/devices/{id}/vibrate
POST /api/v1/devices/{id}/notify
GET  /api/v1/devices/{id}/battery
```

`vibrate`, `notify` e `battery` esistono solo se il driver del dispositivo li
supporta. Il routing verso il gateway è trasparente al client (es. Magoshi).

## 12. Aggiornamenti OTA

- **Edge OTA** — firmware ESP32 via Wi-Fi, verifica immagine, partizioni OTA,
  rollback.
- **Device OTA** — firmware dei dispositivi BLE attraverso l'edge, dove esiste un
  protocollo DFU compatibile (da implementare e verificare per ciascuno).

```
Git repository -> CI/CD -> Firmware artifacts -> BTAGE Core -> Wi-Fi -> ESP32 Edge -> BLE -> Wristband
```

Requisiti: integrità, autenticità, controllo batteria, monitoraggio avanzamento.

## 13. Sicurezza

- Credenziali individuali e revocabili per ogni edge.
- MQTT su TLS, ACL sul broker per isolare i topic di ciascun edge.
- Autorizzazione per dispositivo, provisioning sicuro, protezione credenziali Wi-Fi,
  firmware firmato, disattivazione remota di un edge smarrito.
- I dispositivi circostanti si possono rilevare, ma solo quelli autorizzati sono
  controllabili.

## 14. Struttura proposta della codebase

```
btage/
├── README.md
├── firmware/esp32/
│   ├── CMakeLists.txt
│   ├── sdkconfig.defaults
│   ├── main/
│   └── components/
│       ├── ble_manager/  wifi_manager/  mqtt_transport/  command_router/
│       ├── device_registry/  power_manager/  provisioning/  configuration/
│       └── telemetry/  ota_manager/
├── core/        api/ edge_registry/ device_registry/ device_router/ connection_leases/ mqtt/
├── drivers/     generic-ble/ id115/ id115u/ lt716/
├── protocol/    specification.md schemas/
├── sdk/python/
├── tools/       cli/ simulator/
├── infrastructure/  docker-compose.yml mosquitto/
├── hardware/    xiao-esp32c3/ enclosure/
├── tests/
└── .github/workflows/
```

Il simulatore permette di sviluppare il core senza un ESP32 fisico.

## 15. Roadmap

**Fase 1 — Proof of concept**
- [ ] Avviare ESP-IDF su ESP32-C3
- [ ] Scansione BLE con NimBLE
- [ ] Connessione a una rete Wi-Fi
- [ ] Connessione a Mosquitto via MQTT
- [ ] Pubblicare i dispositivi BLE rilevati

**Fase 2 — Remote BLE**
- [ ] Ricevere comandi MQTT
- [ ] Connessione e discovery GATT
- [ ] Lettura e scrittura remota
- [ ] Inoltro notifiche BLE
- [ ] CLI di test

**Fase 3 — BTAGE Core**
- [ ] Registrare gateway e dispositivi
- [ ] Esporre API HTTP
- [ ] Routing dinamico
- [ ] Timeout e disconnessioni
- [ ] Driver dei braccialetti

**Fase 4 — Personal Edge portatile**
- [ ] Reti Wi-Fi multiple
- [ ] Provisioning
- [ ] Misurare consumo e autonomia
- [ ] OTA del gateway
- [ ] Dispositivo con batteria e involucro

**Fase 5 — Ecosistema distribuito**
- [ ] Roaming tra gateway
- [ ] Leasing delle connessioni
- [ ] Integrazione Magoshi
- [ ] Device OTA compatibili
- [ ] Core distribuito su VPS

## 16. Obiettivo del primo MVP

Dimostrare una sola cosa: **far vibrare un braccialetto attraverso Internet usando
esclusivamente un ESP32 come intermediario Bluetooth.**

Bastano un ESP32 alimentato e collegato al Wi-Fi vicino al braccialetto, un broker
Mosquitto e uno script Python che conosca il protocollo del braccialetto. Niente
dashboard, display, app mobile, roaming o core complesso.

## 17. Visione a lungo termine

Il portachiavi è solo la prima manifestazione fisica di BTAGE. Qualsiasi ESP32
potrebbe diventare un nodo: adattatore USB, wearable, gateway domestico, apparato in
automobile.

BTAGE potrebbe diventare per Bluetooth quello che una VPN è per le reti IP, esponendo
operazioni e risorse BLE anziché pacchetti IP.
