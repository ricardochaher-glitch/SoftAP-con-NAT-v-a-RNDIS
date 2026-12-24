# ESP32-S3 USB SoftAP — Punto WiFi por USB (RNDIS + NAT)

Convierte una **ESP32-S3** en un punto de acceso WiFi portátil: la conectas
por USB a una PC Windows con Ethernet, Windows comparte su internet hacia
la placa, y la placa crea tu red WiFi con clave para que el teléfono navegue.

```
PC con Ethernet ──USB (RNDIS)──> ESP32-S3 ──WiFi SoftAP + NAT──> teléfono
```

Probado en hardware real el 21 de diciembre de 2026: compiló con ESP-IDF,
flasheó, Windows reconoció el adaptador RNDIS y el teléfono navegó por el
SoftAP.

## Hardware

- ESP32-S3-WROOM-1 **N16R8** (16 MB flash, 8 MB PSRAM octal), USB-C nativo.
- PC Windows con Ethernet e internet.

## Cómo funciona

1. La ESP32-S3 se presenta a Windows como tarjeta de red USB **RNDIS**
   (descriptor USB personalizado en `main/main.c`) y pide IP por DHCP.
2. Crea un **SoftAP WPA2** en `192.168.50.1/24`.
3. Con **lwIP NAPT** reenvía el tráfico del teléfono hacia la PC.
   El DNS viene de la PC por DHCP, con `1.1.1.1` de respaldo.

## Uso

1. Copia `main/config_ricardo_ejemplo.h` como `main/config_ricardo.h` y pon
   tu nombre de red y una clave fuerte (8–63 caracteres).
   Ese archivo está en `.gitignore` y **nunca se sube**.
2. Compila y flashea con ESP-IDF v5.5:

   ```bash
   . $HOME/esp/esp-idf/export.sh
   idf.py set-target esp32s3
   idf.py build
   idf.py -p /dev/cu.usbmodemXXXX flash
   ```

   Si no entra en modo descarga: mantén **BOOT**, toca **RST**, suelta BOOT.
3. Conecta la placa a la PC. En Windows abre `ncpa.cpl`, entra a
   **Ethernet → Propiedades → Uso compartido**, marca compartir y elige
   el adaptador de la ESP32 en la lista. La dirección importa: se comparte
   **Ethernet hacia la ESP**, nunca al revés.
4. Conéctate desde el teléfono a tu red WiFi y navega.

En cada PC Windows nueva hay que activar compartir una vez; después queda
guardado. Ese permiso es de Windows y no se puede saltar desde la placa.

## Perfiles desde el teléfono

Conecta el teléfono al Wi-Fi de la ESP32 y abre `http://192.168.50.1`.
La página permite elegir entre dos perfiles y recuerda la selección después
de reiniciar:

- **Windows:** muestra los pasos para compartir Ethernet con el adaptador
  RNDIS de la ESP32.
- **Mac o Linux:** muestra los requisitos y pasos generales para compartir
  la conexión por una interfaz USB.

El selector guarda una guía, no cambia el tipo de USB ni configura el
ordenador. El firmware publicado está configurado para RNDIS y probado en
Windows; para Mac o Linux hace falta compilar y validar un modo USB compatible
(por ejemplo ECM o NCM). La página tampoco puede conceder permisos ni activar
el uso compartido del ordenador.

## Si deja de haber internet

- Si la PC entra en suspensión, corta el USB y el punto WiFi se cae.
  Desactiva la suspensión y la suspensión selectiva de USB en la PC.
- Revisa que la PC siga con internet por Ethernet y presiona **RST** en la placa.

## Seguridad

- Sin clave válida el SoftAP no arranca: nunca queda abierto ni con una
  clave conocida de ejemplo.
- Tu clave vive solo en tu `config_ricardo.h` local.
- Úsalo en tus propias redes y equipos, o con autorización.

## Autor

Ricardo Chavez — criminólogo, aprendiendo ciberseguridad y construyendo
sus propias herramientas de laboratorio.
