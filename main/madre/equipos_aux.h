// Funciones chicas que comparten equipos.cc y aires_ir.cc (definidas en equipos.cc).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct cJSON;
typedef struct httpd_req httpd_req_t;

namespace eqaux {

int64_t AhoraMs();
std::string Texto(const cJSON* obj, const char* campo);
bool Booleano(const cJSON* obj, const char* campo, bool por_defecto);
std::string Normalizar(const std::string& s);
std::vector<std::string> Palabras(const std::string& s);
std::string Hace(int64_t ms);  // "recién", "hace 5 min", "hace 2 h"
std::string HoraActual();      // "15:30"
bool LeerCuerpo(httpd_req_t* req, std::string& cuerpo, size_t maximo);
int ResponderJson(httpd_req_t* req, cJSON* json);  // libera json

}  // namespace eqaux
