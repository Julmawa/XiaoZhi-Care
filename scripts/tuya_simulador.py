#!/usr/bin/env python3
"""Simula una térmica / enchufe Tuya en la PC, para probar la pestaña "Equipos" de XC sin el equipo real.

Habla el protocolo local de Tuya (TCP 6668) en la versión elegida (3.3, 3.4 o 3.5) y manda los
anuncios por UDP como un equipo de verdad (puertos 6667 o 7000), así también se prueba "Buscar en la red".

Uso (necesita "pip install tinytuya"):
    python scripts/tuya_simulador.py --version 3.4
    python scripts/tuya_simulador.py --version 3.5 --id bfsimulador00000001 --clave 0123456789abcdef

Después, en la página de XC: Equipos -> Agregar equipo, con la IP de esta PC, el ID y la clave que muestra.
Tocar Enter en la consola cambia el estado "a mano" (para probar el aviso por Telegram).
"""

import argparse
import hmac
import json
import os
import socket
import struct
import threading
import time
from hashlib import md5, sha256

from tinytuya.core.crypto_helper import AESCipher
from tinytuya.core.message_helper import TuyaMessage, pack_message, parse_header, unpack_message

P55, P66 = 0x000055AA, 0x00006699
NEG_INICIO, NEG_RESP, NEG_FIN = 3, 4, 5
CONTROL, ESTADO, LATIDO, CONSULTA, CONTROL_NUEVO, CONSULTA_NUEVA = 7, 8, 9, 10, 13, 16
SIN_CABECERA = {CONSULTA, CONSULTA_NUEVA, LATIDO, NEG_INICIO, NEG_RESP, NEG_FIN}
CLAVE_UDP = md5(b"yGAdlopoPVldABfn").digest()


class Equipo:
    def __init__(self, dev_id, clave, version):
        self.dev_id = dev_id
        self.clave = clave.encode()
        self.version = version
        self.dps = {"1": False, "9": 0, "17": 0, "18": 0, "19": 0, "20": 2200}
        self.lock = threading.Lock()
        self.clientes = []

    def cambiar(self, valor, origen):
        with self.lock:
            self.dps["1"] = bool(valor)
            self.dps["18"] = 4300 if valor else 0      # corriente (mA), como una térmica con medidor
            self.dps["19"] = 9500 if valor else 0      # potencia (0,1 W)
        print(f"  -> {'PRENDIDO' if valor else 'APAGADO'} ({origen})")


class Conexion(threading.Thread):
    def __init__(self, eq, sock, dir_):
        super().__init__(daemon=True)
        self.eq, self.sock, self.dir = eq, sock, dir_
        self.v = float(eq.version)
        self.clave = eq.clave          # cambia a la de sesión en 3.4 / 3.5
        self.seq = 100
        self.nonce_local = None
        self.nonce_remoto = os.urandom(16)

    # ---------------------------------------------------------------- envío
    def enviar(self, cmd, plano, con_codigo=True):
        self.seq += 1
        if self.v >= 3.5:
            datos = plano if cmd in SIN_CABECERA or not plano else self.cabecera() + plano
            msg = TuyaMessage(self.seq, cmd, 0 if con_codigo else None, datos, 0, True, P66, True)
            trama = pack_message(msg, hmac_key=self.clave)
        else:
            if self.v >= 3.4:
                datos = plano if cmd in SIN_CABECERA else self.cabecera() + plano
                carga = AESCipher(self.clave).encrypt(datos, False) if plano else b""
            else:
                carga = AESCipher(self.clave).encrypt(plano, False) if plano else b""
                if plano and cmd not in SIN_CABECERA:
                    carga = self.cabecera() + carga
            if con_codigo:
                carga = struct.pack(">I", 0) + carga
            msg = TuyaMessage(self.seq, cmd, None, carga, 0, True, P55, None)
            trama = pack_message(msg, hmac_key=self.clave if self.v >= 3.4 else None)
        self.sock.sendall(trama)

    def cabecera(self):
        return self.eq.version.encode() + b"\x00" * 12

    def enviar_estado(self, cmd, con_codigo):
        with self.eq.lock:
            dps = dict(self.eq.dps)
        if self.v >= 3.4:
            j = {"protocol": 4, "t": int(time.time()), "data": {"dps": dps}}
        else:
            j = {"devId": self.eq.dev_id, "dps": dps, "t": int(time.time())}
        self.enviar(cmd, json.dumps(j, separators=(",", ":")).encode(), con_codigo)

    # ---------------------------------------------------------------- recepción
    def run(self):
        print(f"Conexión de {self.dir[0]}")
        self.eq.clientes.append(self)
        buf = b""
        try:
            while True:
                d = self.sock.recv(1024)
                if not d:
                    break
                buf += d
                while len(buf) >= 16:
                    h = parse_header(buf)
                    if len(buf) < h.total_length:
                        break
                    trama, buf = buf[:h.total_length], buf[h.total_length:]
                    self.atender(trama, h)
        except (ConnectionError, OSError) as e:
            print("  conexión cortada:", e)
        except Exception as e:  # noqa: BLE001 - mostrar cualquier error del lado del cliente
            print("  ERROR del cliente:", repr(e))
        finally:
            self.eq.clientes.remove(self)
            self.sock.close()
            print(f"Desconectó {self.dir[0]}")

    def atender(self, trama, h):
        clave_hmac = self.clave if self.v >= 3.4 else None
        msg = unpack_message(trama, hmac_key=clave_hmac, header=h, no_retcode=True)
        if not msg.crc_good:
            print("  ERROR: CRC/HMAC incorrecto -> clave equivocada del lado de XC")
            return
        datos = msg.payload
        if self.v < 3.5:
            if self.v < 3.4 and datos[:3] == self.cabecera()[:3]:
                datos = datos[15:]
            datos = AESCipher(self.clave).decrypt(datos, False, decode_text=False, verify_padding=True)
            if self.v >= 3.4 and datos[:3] == self.cabecera()[:3]:
                datos = datos[15:]
        elif datos[:3] == self.cabecera()[:3]:
            datos = datos[15:]
        cmd = msg.cmd
        print(f"  recibido cmd {cmd}: {datos[:80]!r}")

        if cmd == NEG_INICIO:
            self.nonce_local = datos[:16]
            firma = hmac.new(self.eq.clave, self.nonce_local, sha256).digest()
            self.enviar(NEG_RESP, self.nonce_remoto + firma)
        elif cmd == NEG_FIN:
            esperado = hmac.new(self.eq.clave, self.nonce_remoto, sha256).digest()
            if datos[:32] != esperado:
                print("  ERROR: la negociación no coincide")
                return
            x = bytes(a ^ b for a, b in zip(self.nonce_local, self.nonce_remoto))
            c = AESCipher(self.eq.clave)
            if self.v >= 3.5:
                self.clave = c.encrypt(x, use_base64=False, pad=False, iv=self.nonce_local[:12])[12:28]
            else:
                self.clave = c.encrypt(x, False, pad=False)
            print("  clave de sesión lista")
        elif cmd in (CONSULTA, CONSULTA_NUEVA):
            self.enviar_estado(cmd, True)
        elif cmd in (CONTROL, CONTROL_NUEVO):
            j = json.loads(datos)
            dps = j.get("dps") or j.get("data", {}).get("dps", {})
            if "1" in dps:
                self.eq.cambiar(dps["1"], "XC")
            self.enviar(cmd, b"", True)                 # acuse vacío, como los equipos reales
            time.sleep(0.15)
            self.enviar_estado(ESTADO, True)           # y después el estado nuevo
        elif cmd == LATIDO:
            self.enviar(LATIDO, b"", True)


def anunciar(eq, ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    j = json.dumps({"ip": ip, "gwId": eq.dev_id, "active": 2, "ability": 0, "mode": 0, "encrypt": True,
                    "productKey": "simulador", "version": eq.version}).encode()
    while True:
        if eq.version == "3.5":
            msg = TuyaMessage(0, 0x13, None, j, 0, True, P66, True)
            trama, puerto = pack_message(msg, hmac_key=CLAVE_UDP), 7000
        else:
            carga = struct.pack(">I", 0) + AESCipher(CLAVE_UDP).encrypt(j, False)
            trama, puerto = pack_message(TuyaMessage(0, 0x13, None, carga, 0, True, P55, None)), 6667
        try:
            s.sendto(trama, ("255.255.255.255", puerto))
        except OSError:
            pass
        time.sleep(5)


def ip_local():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--version", choices=["3.3", "3.4", "3.5"], default="3.4")
    ap.add_argument("--id", default="bfsimulador00000001")
    ap.add_argument("--clave", default="0123456789abcdef")
    ap.add_argument("--puerto", type=int, default=6668)
    ap.add_argument("--sin-anuncios", action="store_true", help="no mandar anuncios UDP")
    a = ap.parse_args()
    if len(a.clave) != 16:
        ap.error("la clave tiene que tener 16 caracteres")

    eq = Equipo(a.id, a.clave, a.version)
    ip = ip_local()
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", a.puerto))
    srv.listen(4)
    print(f"Equipo Tuya simulado (versión {a.version})\n  IP:    {ip}\n  ID:    {a.id}\n  Clave: {a.clave}\n"
          "Enter = cambiar el estado a mano. Ctrl+C para salir.")
    if not a.sin_anuncios:
        threading.Thread(target=anunciar, args=(eq, ip), daemon=True).start()

    def aceptar():
        while True:
            c, d = srv.accept()
            Conexion(eq, c, d).start()

    threading.Thread(target=aceptar, daemon=True).start()
    try:
        while True:
            input()
            eq.cambiar(not eq.dps["1"], "a mano")
            for c in list(eq.clientes):
                try:
                    c.enviar_estado(ESTADO, True)
                except OSError:
                    pass
    except EOFError:            # sin consola (corriendo de fondo): seguir atendiendo
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
