# Sensor Autónomo de Detección de Fugas de Agua

Prototipo IoT basado en **ESP32-C3 SuperMini** que detecta fugas de agua y envía notificaciones vía WiFi a un servidor remoto.

## Características

- Detección de fugas mediante sensor resistivo (dos cables con ruptura + resistencia 10 kΩ)
- Medición de batería Li-Po a través de divisor de voltaje 100k:100k
- Configuración inalámbrica via interfaz web (modo Access Point)
- Envío periódico de métricas HTTP POST al endpoint configurado
- Reconexión WiFi automática
- Persistencia en EEPROM
- Bucle `loop()` no bloqueante con `millis()`

## Hardware

| Componente | Cantidad |
|---|---|
| ESP32-C3 SuperMini | 1 |
| Módulo TP4056 | 1 |
| Batería Li-Po 3.7V 370 mAh | 1 |
| Resistencia 100 kΩ | 2 |
| Resistencia 10 kΩ | 1 |
| Cable conductor | 2 |

## Pines

| Pin | Función |
|---|---|
| GPIO0 | ADC — batería (divisor 100k:100k) |
| GPIO1 | ADC — sensor de fugas |
| GPIO8 | LED de estado |
| GPIO9 | Botón BOOT — alterna modo AP |

## Uso

1. Cargar `sensor.ino` en el ESP32-C3 usando Arduino IDE.
2. En el primer arranque, pulsar el botón BOOT para activar el modo AP.
3. Conectarse a la red WiFi `SensorConfig` (sin contraseña).
4. Abrir `http://192.168.4.1` y configurar SSID, contraseña, URL del API y el intervalo.
5. El dispositivo se reiniciará y comenzará a reportar métricas al servidor.

## Materia

Integración Tecnológica — Segundo Parcial

## Documentación

- `INFORME.pdf` / `INFORME.docx` — informe completo del proyecto
- `leak_detect.h` — detector dinámico de fugas (línea base por mediana, umbrales de subida/liberación)
- `media/` — esquema de conexiones, diagrama de flujo, fotos del prototipo, capturas de Home Assistant y Telegram, video demostrativo
