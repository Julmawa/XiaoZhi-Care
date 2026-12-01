# Equipos de la casa (Tuya / Smart Life) en XC

XC puede prender y apagar térmicas y enchufes WiFi Tuya / Smart Life **por la red local**, sin pasar
por la nube de Tuya. Se activa con `CONFIG_MADRE_EQUIPOS` (por ahora sólo en la configuración
"Pruebas LCD").

## Cómo funciona

- **Página web** (pestaña 🔌 Equipos): se registra cada equipo con nombre, ID, clave local, IP y
  versión del protocolo. Tiene botones Probar, Detectar versión, Prender y Apagar. Si un equipo no
  está registrado, XC no lo toca.
- **Voz**: "Sofía, prendé el aire". XC siempre pregunta antes ("¿Querés que prenda el aire?") y sólo
  lo hace si ella dice que sí (la confirmación la exige el firmware, no sólo la IA). Cada orden por
  voz llega como aviso por Telegram.
- **Telegram**: `/equipos` muestra el estado de cada equipo con botones Prender / Apagar.
- **Avisos**: XC consulta los equipos cada minuto. Si uno cambia sin que XC lo haya pedido (desde
  la app, a mano o porque saltó la térmica) o deja de responder unos minutos, avisa por Telegram.

## Sacar el ID y la clave local (una sola vez)

La clave local no se ve en la app Smart Life: se saca con tinytuya desde la PC.

1. Instalar y configurar el equipo en la app **Smart Life** (WiFi de 2,4 GHz de la casa).
2. Crear una cuenta gratis en <https://iot.tuya.com>, crear un "Cloud Project" (Smart Home,
   centro de datos "Western America") y en *Devices → Link App Account* escanear el QR con Smart Life.
3. En la PC: `pip install tinytuya` y después `python -m tinytuya wizard` (pide el Access ID y el
   Access Secret del proyecto). Deja un archivo `devices.json` con el `id` y la `key` de cada equipo.
4. En la página de XC → Equipos → **Pegar devices.json**, y después **Buscar en la red** para que
   complete la IP y la versión. Revisar cuáles maneja mamá por voz.

La cuenta de iot.tuya.com sólo se usa para este paso: si después vence, XC sigue funcionando.
La clave local cambia si el equipo se borra y se vuelve a agregar en Smart Life; en ese caso hay
que repetir el paso 3 y pegar el devices.json de nuevo.

Conviene fijar la IP de cada equipo en el router (reserva DHCP). Si igual cambia, **Buscar en la
red** la corrige sola.

## Probar sin el equipo real

`scripts/tuya_simulador.py` simula una térmica en la PC (necesita `pip install tinytuya`):

```
python scripts/tuya_simulador.py --version 3.4
```

Muestra la IP, el ID y la clave para cargar en la página. Enter en la consola cambia el estado
"a mano" (para probar el aviso por Telegram).

## Detalles técnicos

- Protocolo local Tuya 3.3 (AES-ECB + CRC), 3.4 (clave de sesión, AES-ECB + HMAC-SHA256) y 3.5
  (clave de sesión, AES-GCM) en `main/madre/tuya_local.cc`, con PSA Crypto de ESP-IDF.
- Lógica (tarea propia, voz, Telegram, página) en `main/madre/equipos.cc`. Los datos se guardan
  en la sección `equipos` de la partición NVS `madre`.
- El dato 1 (`dp`) es casi siempre el interruptor. Si no, "Probar" muestra todos los datos del
  equipo para elegir el que es verdadero / falso.
- Los equipos Tuya aceptan pocas conexiones locales a la vez: si hay otro sistema local (por
  ejemplo Home Assistant con tuya-local) puede haber choques.

## Aires con control remoto (Broadlink)

Un emisor infrarrojo Broadlink (RM pro, RM mini 3, RM4 mini / pro) hace de control remoto del
aire: XC prende, apaga y pone la temperatura como si se usara el control. Sirve aunque el split
no vuelva solo después de un corte de luz.

1. El Broadlink tiene que estar configurado en la app Broadlink, **desbloqueado** (en la app:
   ajustes del equipo → "Bloquear equipo" apagado) y en el mismo WiFi que XC.
2. En la página → Equipos → **Buscar Broadlink en la red** → Agregar.
3. **Agregar aire**: nombre, Broadlink que lo "ve" y, si tiene, la térmica Tuya que le da
   corriente. Guardar.
4. Aprender botones (✏️ del aire): **＋ Apagar**, **＋ Encender** y **＋ Temperatura** (frío o
   calor, por ejemplo 22°, 24° y 26°). El Broadlink escucha 25 segundos: se apunta el control del
   aire al Broadlink, de cerca, y se aprieta el botón. Los controles de aire mandan todo el estado
   en cada botón; para aprender "frío 24°" se deja el control en frío 25° y se aprieta bajar.
5. Probar cada botón desde la tarjeta del aire.

Por voz: "prendé el aire del dormitorio", "poné el aire a 24" (siempre pregunta antes). Por
Telegram, /equipos muestra botones de encender, apagar y temperaturas.

Si el aire tiene térmica asociada y está cortada, XC la prende, espera 5 segundos y después manda
el infrarrojo. Esa térmica deja de manejarse sola por voz, para que "el aire" no sean dos cosas.

XC no ve el aire: sólo sabe la última orden que mandó. Los códigos aprendidos se guardan en la
partición `madre` (espacio de nombres `madreir`, uno por botón, entre 0,5 y 1 KB cada uno); la
página muestra cuánto lugar queda. Código: `main/madre/broadlink_local.cc` (protocolo) y
`main/madre/aires_ir.cc`.

### Otros dispositivos con control remoto

"Agregar dispositivo" permite elegir aire, televisor, ventilador u otro. Además de Apagar y
Encender (y Temperatura para los aires), cada uno puede tener **otros botones** con nombre
("subir volumen", "canal 5", "velocidad"). Por voz: "subí el volumen de la tele" (herramienta
`self.madre.remote_button`, siempre con confirmación).

## Avisos por Telegram

En Ajustes → **Avisos por Telegram** hay una casilla por cada aviso automático (arranque, dirección
de la página, remedios, recordatorios, presión, equipos por voz, cambios y fallas de equipos). Se
guardan en `ajustes.avisos` (si falta una clave, se manda). Los pedidos de ayuda se mandan siempre.
