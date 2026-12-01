// Control local de equipos Tuya / Smart Life (térmicas, enchufes) por la red WiFi de la casa.
//
// Habla el protocolo local de Tuya (puerto TCP 6668) en sus versiones 3.3, 3.4 y 3.5, sin pasar
// por la nube. Para cada equipo hace falta su ID, su IP y su "clave local" (local key), que se
// sacan una sola vez con "python -m tinytuya wizard" desde la PC.
//
// Todas las funciones bloquean (hasta unos segundos): llamarlas desde una tarea propia, nunca
// desde la tarea principal ni desde las de audio.

#pragma once

#include <string>
#include <vector>

namespace tuya {

struct Equipo {
    std::string dev_id;   // "bf1234..." (ID del equipo en Smart Life)
    std::string ip;       // "192.168.1.50"
    std::string clave;    // clave local: 16 caracteres
    std::string version;  // "3.3", "3.4" o "3.5"
    int dp = 1;           // número de dato del interruptor (casi siempre 1)
};

struct Resultado {
    bool ok = false;  // el equipo respondió y se entendió la respuesta
    bool tiene_estado = false;
    bool encendido = false;  // valor del dato "dp" (si tiene_estado)
    std::string dps;         // todos los datos que informó, en JSON ({"1":true,"9":0,...})
    std::string error;       // en castellano, para mostrar
};

// Lee el estado actual.
Resultado Consultar(const Equipo& equipo);

// Prende o apaga (dato "dp") y devuelve el estado que informa el equipo después.
Resultado Cambiar(const Equipo& equipo, bool encender);

// Prueba 3.5, 3.4 y 3.3 hasta que una responda. Devuelve la versión que anduvo ("" si ninguna).
std::string DetectarVersion(const Equipo& equipo, Resultado* resultado);

// Escucha los anuncios que mandan los equipos Tuya por la red (cada ~5 s) durante "ms".
struct Encontrado {
    std::string dev_id;
    std::string ip;
    std::string version;
};
std::vector<Encontrado> Buscar(int ms);

// Valida los datos (para la página web). Devuelve "" si están bien.
std::string Validar(const Equipo& equipo);

}  // namespace tuya
