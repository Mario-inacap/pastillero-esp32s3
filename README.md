# Pastillero inteligente con ESP32-S3

Dispensador de pastillas de 3 compartimientos que avisa con luz y sonido a la hora programada, gira solo hasta el compartimiento correcto, detecta cuándo este se abre y registra la toma. Pensado para personas con diabetes tipo 2 que necesitan tomar su medicación a horario.

Proyecto del *Taller de Diseño de Proyectos Electrónicos* (INACAP, 2025), desarrollado en equipo de dos personas. **Es un prototipo académico, no un dispositivo médico.**

![Base impresa en 3D con 3 compartimientos](docs/base-impresa.jpg)

## ¿Qué hace?

- Gira un motor paso a paso hasta el compartimiento que corresponde a cada alarma.
- Hace parpadear LED y suena un buzzer hasta que se abre el compartimiento (lo detecta un final de carrera) o se presiona el botón de parada.
- Guarda hasta 10 alarmas, cada una con hora, minuto y compartimiento.
- Sincroniza la hora por Internet (NTP), así que no necesita un reloj externo.
- Registra cada toma con fecha y hora, y guarda en memoria las posiciones calibradas aunque se corte la energía.
- Apaga las bobinas del motor al terminar de girar, para reducir el consumo y el calentamiento del ULN2003.
- Expone una API REST para configurar alarmas, calibrar y consultar el estado desde una app.

## Hardware

| Componente | Detalle |
|---|---|
| Microcontrolador | Módulo ESP32-S3-WROOM-1 |
| Motor | Paso a paso 28BYJ-48 (2048 pasos por vuelta), por conector JST-PH de 5 pines |
| Driver del motor | ULN2003 |
| Detección de apertura | 3 finales de carrera (uno por compartimiento) |
| Avisos | 3 placas de indicadores con 4 LED cada una (12 en total) y 1 buzzer |
| Control manual | 1 pulsador de parada |
| Placas | 2 diseños de PCB propios en EasyEDA: principal (71,5 × 55,1 mm) e indicadores (45 × 25,6 mm) |
| Alimentación | 5 V desde un cargador de celular, por conector jack a Molex; regulador AMS1117 de 3,3 V para el ESP32-S3 |

### Pines

| Función | GPIO |
|---|---|
| Motor, entradas del ULN2003 (1 a 4) | 17, 16, 15, 7 |
| Placas de LED (compartimientos 1 a 3), conectores JP1 a JP3 | 4, 5, 6 |
| Finales de carrera (1 a 3), conectores P1 a P3 | 10, 11, 12 |
| Pulsador de parada, conector P4 | 13 |
| Buzzer (en la placa) | 35 |

## Placas (PCB)

**Placa principal (V.1)**
- ESP32-S3-WROOM-1, ULN2003 para el motor y AMS1117 que baja los 5 V a 3,3 V.
- Capacitores de 10 µF en las líneas de 5 V y 3,3 V, y un LED de encendido con resistencia de 220 Ω.
- Conectores: JST-PH de 5 pines para el motor, P5 de 2 pines para la alimentación (5 V y GND), P1 a P4 de 2 pines para los tres finales de carrera y el pulsador (el firmware usa la resistencia pull-up interna), y JP1 a JP3 de 3 pines (5 V, GND y GPIO) para las placas de LED.

**Placa de indicadores (se usan 3, una por compartimiento)**
- 4 LED de 5 mm con resistencias de 220 Ω y un optoacoplador PC123.
- Se conecta con 3 pines (5 V, GND y GPIO). El GPIO de 3,3 V activa el optoacoplador, que enciende los 4 LED a 5 V sin que su corriente pase por el microcontrolador.

![Placa principal](hardware/pcb-principal-layout.png)
![Placas de indicadores](docs/placas-indicadores.jpg)

Los esquemáticos están en `hardware/esquematico-principal.png` y `hardware/esquematico-indicadores.png`, y los diseños editables de EasyEDA en `hardware/*.json`.

## Cómo funciona

1. Al encender, se conecta al Wi-Fi, sincroniza la hora por NTP, monta el sistema de archivos SPIFFS y carga las posiciones guardadas y el historial.
2. En el bucle principal atiende las peticiones HTTP y compara la hora actual con la tabla de alarmas.
3. Cuando coincide una alarma, el motor se mueve a la posición del compartimiento y comienza el aviso.
4. El aviso termina cuando se detecta la apertura del compartimiento (con antirrebote por software) o se presiona el pulsador. Entonces se registra la toma en el historial.
5. Las alarmas se reinician cada medianoche.

## API REST

Todas las respuestas son JSON y tienen CORS habilitado.

| Método | Ruta | Descripción |
|---|---|---|
| POST | `/update_alarms` | Reemplaza las alarmas. Ejemplo: `{"alarms":[{"h":8,"m":30,"c":0}]}` (hora, minuto, compartimiento 0 a 2) |
| GET | `/alarms` | Lista las alarmas activas |
| GET | `/history` | Historial de tomas (compartimiento y marca de tiempo Unix) |
| GET | `/status` | IP, compartimiento actual, alarma activa, modo prueba y segundos hasta la próxima alarma |
| GET | `/time` | Hora actual obtenida por NTP |
| POST | `/start_test`, `/stop_test` | Modo prueba: recorre los 3 compartimientos |
| POST | `/config_steps` | Fija la posición en pasos de cada compartimiento. Ejemplo: `{"steps":[0,682,1364]}` |
| POST | `/move_rel` | Mueve el motor una cantidad relativa de pasos. Ejemplo: `{"steps":100}` |
| POST | `/save_pos` | Guarda la posición actual como la de un compartimiento. Ejemplo: `{"comp":0}` |
| GET | `/pos` | Posición actual y posiciones guardadas |

También acepta comandos por el puerto serie (115200 baudios): `L` prueba LED y buzzer, `M` avanza al siguiente compartimiento.

## Puesta en marcha

1. Instala el soporte para ESP32 en el Arduino IDE y elige tu placa ESP32-S3.
2. Instala la librería **ArduinoJson** (el código usa su API de la serie 6). `Stepper`, `WiFi`, `WebServer` y `SPIFFS` vienen con el núcleo de ESP32.
3. Abre `firmware/Pastillero/Pastillero.ino` en el Arduino IDE. En esa misma carpeta, copia `secrets.h.example` como `secrets.h` y escribe los datos de tu red (define las variables `ssid` y `password` que usa el firmware). **No subas `secrets.h` a GitHub** (el `.gitignore` ya lo excluye).
4. Ajusta la zona horaria en `gmtOffset_sec` y `daylightOffset_sec` según tu país.
5. Carga el firmware y abre el monitor serie a 115200 baudios para ver la dirección IP.
6. Calibra cada compartimiento con `/move_rel` y `/save_pos`, o con `/config_steps`.

## Problemas encontrados y cómo se resolvieron

| Problema | Solución |
|---|---|
| Pistas a 90° en el primer diseño de la PCB, que pueden captar ruido y retener ácido al grabar | Se rediseñó todo el ruteo con ángulos de 45° |
| Pistas de señal bajo la zona de la antena del ESP32-S3, que bloqueaban el Wi-Fi y la sincronización NTP | Se despejó por completo el área de radiofrecuencia |
| El ataque con ácido dejó las pistas muy delgadas y el cobre se levantaba al soldar | Baño de estaño en toda la placa, que la reforzó y la protegió de la corrosión, sin fabricar una nueva |
| La base y la tapa impresas no encajaban por no considerar la tolerancia del material | Se ajustaron las medidas en el CAD |
| Demasiadas divisiones que dificultaban el movimiento y la dosificación | Se simplificó a 3 compartimientos grandes, con menos torque requerido y más fácil de limpiar |
| Caracteres inválidos en el JSON impedían leer las alarmas enviadas por la app | Se corrigió el código y se usó ArduinoJson |

![Primer diseño de la PCB, con pistas a 90° y bajo la antena](docs/pcb-primer-diseno.png)
![PCB tras el grabado con ácido](docs/pcb-grabada.jpg)
![Primer diseño de la base, con demasiadas divisiones](docs/base-3d-primer-diseno.png)
![Tapa final](docs/tapa-final.jpg)

## Estructura del repositorio

```
pastillero-esp32s3/
├── README.md
├── .gitignore
├── firmware/
│   └── Pastillero/
│       ├── Pastillero.ino
│       └── secrets.h.example
├── hardware/
│   ├── esquematico-principal.png
│   ├── esquematico-indicadores.png
│   ├── pcb-principal-layout.png
│   ├── pcb-principal.json         # diseño editable de EasyEDA
│   └── pcb-indicadores.json       # diseño editable de EasyEDA
└── docs/                          # fotos y capturas del proceso
```

## Mejoras futuras

- Batería de respaldo (UPS), para que un corte de luz no haga perder una dosis.
- Pantalla OLED para mostrar mensajes al paciente sin depender de la app.
- HTTPS y autenticación en la API, porque maneja datos de medicación.
- Carcasa por inyección de plástico o resina, para mejorar la higiene y la resistencia.

## Herramientas

EasyEDA y KiCad (esquemáticos y PCB), Proteus (simulación de las etapas de potencia y del PC123), Autodesk Inventor y Fusion 360 (modelado 3D), Arduino IDE (firmware en C++), ArduinoJson.