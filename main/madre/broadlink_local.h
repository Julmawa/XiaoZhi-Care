// Control local de emisores infrarrojos Broadlink (RM pro, RM mini 3, RM4 mini / pro) por la red
// WiFi.
//
// Protocolo UDP al puerto 80, cifrado AES-128-CBC. Cada operación se autentica de nuevo (son
// equipos que se reinician seguido y la clave de sesión no dura). Sólo funciona con equipos
// desbloqueados en la app Broadlink.
//
// Todas las funciones bloquean (hasta unos segundos): llamarlas desde una tarea propia.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace broadlink {

struct Control {
    std::string ip;   // "192.168.0.47"
    std::string mac;  // "aa:bb:cc:dd:ee:01"
    int devtype = 0;  // tipo de equipo (0x2787 RM pro, 0x520c RM4 mini...)
};

// Los RM4 y los RM mini 3 nuevos (tipo >= 0x5000) agregan el largo al principio de cada orden.
bool EsRm4(int devtype);

struct Encontrado {
    Control control;
    std::string nombre;  // el que tiene en la app Broadlink
    std::string modelo;  // "RM pro", "RM4 mini"... (aproximado)
    bool bloqueado = false;
};
// Busca por toda la red (ip vacía) o pregunta a una IP (algunos RM4 no contestan la búsqueda
// general).
std::vector<Encontrado> Buscar(int ms, const std::string& ip = "");

// Manda un código infrarrojo aprendido. Devuelve "" si salió bien, o el error en castellano.
std::string Enviar(const Control& control, const std::vector<uint8_t>& codigo);

// Pone el equipo a escuchar y espera hasta "ms" a que se apriete un botón del control remoto.
std::string Aprender(const Control& control, int ms, std::vector<uint8_t>& codigo);

std::string Validar(const Control& control);

}  // namespace broadlink
