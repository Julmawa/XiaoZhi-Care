// Equipos de la casa (Tuya / Smart Life). Ver equipos.h.

#include "equipos.h"

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>

#include "equipos_aux.h"
#include "madre.h"
#include "mcp_server.h"
#include "telegram_bot.h"

#define TAG "Equipos"

namespace {

constexpr size_t kMaxEquipos = 10;
constexpr int64_t kCadaConsulta = 60 * 1000;  // consulta periódica
constexpr int64_t kConfirmacionVale = 2 * 60 * 1000;

}  // namespace

namespace eqaux {

int64_t AhoraMs() { return esp_timer_get_time() / 1000; }

std::string Texto(const cJSON* obj, const char* campo) {
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, campo);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

bool Booleano(const cJSON* obj, const char* campo, bool por_defecto) {
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, campo);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : por_defecto;
}

// Minúsculas y sin tildes, para comparar lo que dice la usuaria con los nombres
std::string Normalizar(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = s[i];
        if (c == 0xC3 && i + 1 < s.size()) {
            unsigned char d = s[++i];
            switch (d) {
                case 0xA1:
                case 0x81:
                    out += 'a';
                    break;
                case 0xA9:
                case 0x89:
                    out += 'e';
                    break;
                case 0xAD:
                case 0x8D:
                    out += 'i';
                    break;
                case 0xB3:
                case 0x93:
                    out += 'o';
                    break;
                case 0xBA:
                case 0x9A:
                case 0xBC:
                case 0x9C:
                    out += 'u';
                    break;
                case 0xB1:
                case 0x91:
                    out += 'n';
                    break;
                default:
                    break;
            }
            continue;
        }
        out += isalnum(c) ? (char)tolower(c) : ' ';
    }
    return out;
}

std::vector<std::string> Palabras(const std::string& s) {
    static const char* const kVacias[] = {"el",  "la", "los", "las", "lo", "de",
                                          "del", "al", "un",  "una", "mi"};
    std::vector<std::string> v;
    size_t i = 0;
    std::string n = Normalizar(s);
    while (i < n.size()) {
        while (i < n.size() && n[i] == ' ')
            i++;
        size_t j = i;
        while (j < n.size() && n[j] != ' ')
            j++;
        if (j > i) {
            std::string p = n.substr(i, j - i);
            bool vacia = false;
            for (auto* x : kVacias)
                vacia = vacia || p == x;
            static const char* const kNumeros[] = {"cero",  "uno",  "dos",   "tres", "cuatro",
                                                   "cinco", "seis", "siete", "ocho", "nueve"};
            for (int k = 0; k < 10; k++) {
                if (p == kNumeros[k])
                    p = std::to_string(k);
            }
            if (!vacia)
                v.push_back(p);
        }
        i = j;
    }
    return v;
}

std::string Hace(int64_t ms) {
    int64_t min = (AhoraMs() - ms) / 60000;
    if (min < 1)
        return "recién";
    if (min < 60)
        return "hace " + std::to_string(min) + " min";
    return "hace " + std::to_string(min / 60) + " h";
}

std::string HoraActual() {
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
    return buf;
}

bool LeerCuerpo(httpd_req_t* req, std::string& cuerpo, size_t maximo) {
    if (req->content_len == 0 || req->content_len > maximo)
        return false;
    cuerpo.assign(req->content_len, '\0');
    size_t recibido = 0;
    while (recibido < req->content_len) {
        int r = httpd_req_recv(req, cuerpo.data() + recibido, req->content_len - recibido);
        if (r == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (r <= 0)
            return false;
        recibido += r;
    }
    return true;
}

int ResponderJson(httpd_req_t* req, cJSON* json) {
    char* txt = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    int r = httpd_resp_sendstr(req, txt ? txt : "{}");
    if (txt)
        cJSON_free(txt);
    return r;
}

}  // namespace eqaux

using namespace eqaux;

// ----------------------------------------------------------------------------
// Arranque y lista de equipos
// ----------------------------------------------------------------------------
void Equipos::Start() {
    if (iniciado_)
        return;
    iniciado_ = true;
    RegistrarHerramientas();
    RegistrarTelegram();
    // 8 KB: cifrado (PSA) y JSON chicos
    xTaskCreate(&Equipos::TareaEntrada, "equipos", 8192, this, 2, nullptr);
}

bool Equipos::Convertir(const cJSON* item, Registro& r) {
    if (!cJSON_IsObject(item))
        return false;
    r.nombre = Texto(item, "nombre");
    r.apodos = Texto(item, "apodos");
    r.e.dev_id = Texto(item, "devId");
    r.e.ip = Texto(item, "ip");
    r.e.clave = Texto(item, "clave");
    r.e.version = Texto(item, "version");
    if (r.e.version.empty())
        r.e.version = "3.4";
    const cJSON* dp = cJSON_GetObjectItemCaseSensitive(item, "dp");
    r.e.dp = cJSON_IsNumber(dp) ? dp->valueint : 1;
    r.voz = Booleano(item, "voz", true);
    r.confirmar = Booleano(item, "confirmar", true);
    r.avisar = Booleano(item, "avisar", true);
    if (r.nombre.empty())
        r.nombre = "el equipo " + r.e.dev_id.substr(0, 6);
    return !r.e.dev_id.empty();
}

std::vector<Equipos::Registro> Equipos::Leer() {
    std::vector<Registro> lista;
    cJSON* raiz = cJSON_Parse(Madre::GetInstance().GetSeccion("equipos").c_str());
    const cJSON* item;
    cJSON_ArrayForEach (item, raiz) {
        Registro r;
        if (Convertir(item, r) && lista.size() < kMaxEquipos)
            lista.push_back(std::move(r));
    }
    cJSON_Delete(raiz);
    return lista;
}

// Elige el equipo que nombró la usuaria ("el aire", "la estufa del living") entre los candidatos
// (nombre y apodos de cada uno). Devuelve -1 si no hay ninguno o si hay más de uno igual de
// parecido.
int Equipos::Elegir(const std::vector<Candidato>& lista, const std::string& dicho, bool solo_voz) {
    // Una palabra dicha coincide con una del nombre si es igual, o si las dos son largas y una
    // empieza con la otra ("aires" / "aire", "dormi" / "dormitorio").
    auto coincide = [](const std::string& p, const std::vector<std::string>& nombres) {
        for (const auto& w : nombres) {
            if (w == p)
                return true;
            if (p.size() >= 4 && w.size() >= 4 && (w.rfind(p, 0) == 0 || p.rfind(w, 0) == 0))
                return true;
        }
        return false;
    };
    auto es_numero = [](const std::string& p) {
        return !p.empty() && p.find_first_not_of("0123456789") == std::string::npos;
    };

    const auto palabras = Palabras(dicho);
    std::vector<std::vector<std::string>> nombres(lista.size());
    for (size_t i = 0; i < lista.size(); i++)
        nombres[i] = Palabras(lista[i].nombres);

    int mejor = -1;
    int mejor_puntos = 0;
    bool empate = false;
    int candidatos = 0;
    int unico = -1;
    for (size_t i = 0; i < lista.size(); i++) {
        if (solo_voz && !lista[i].voz)
            continue;
        candidatos++;
        unico = (int)i;
        int puntos = 0;
        bool descartado = false;
        for (const auto& p : palabras) {
            if (coincide(p, nombres[i])) {
                puntos++;
                continue;
            }
            // Dijo un número que no es el de este equipo ("el aire 2" no es "AIRE 1")
            if (es_numero(p)) {
                descartado = true;
                break;
            }
            // Dijo una palabra que es de otro equipo ("comedor" no es el del dormitorio)
            for (size_t k = 0; k < lista.size() && !descartado; k++) {
                if (k != i && coincide(p, nombres[k]))
                    descartado = true;
            }
            if (descartado)
                break;
        }
        if (descartado || puntos == 0)
            continue;
        if (puntos > mejor_puntos) {
            mejor = (int)i;
            mejor_puntos = puntos;
            empate = false;
        } else if (puntos == mejor_puntos) {
            empate = true;
        }
    }
    if (mejor >= 0 && !empate)
        return mejor;
    // Si hay uno solo y no dijo ningún nombre en particular, es ése
    if (candidatos == 1 && palabras.empty())
        return unico;
    return -1;
}

// ----------------------------------------------------------------------------
// Tarea: habla con los equipos (bloquea hasta unos segundos por equipo)
// ----------------------------------------------------------------------------
std::shared_ptr<Equipos::Espera> Equipos::Encolar(const Registro& reg, int accion,
                                                  const std::string& origen) {
    auto espera = std::make_shared<Espera>();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cola_.size() >= 6)
            return nullptr;
        cola_.push_back(Orden{reg, accion, origen, espera});
    }
    cv_.notify_one();
    return espera;
}

std::shared_ptr<Equipos::Espera> Equipos::EncolarTrabajo(std::function<tuya::Resultado()> trabajo) {
    auto espera = std::make_shared<Espera>();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cola_.size() >= 6)
            return nullptr;
        Orden o;
        o.accion = kConsultar;
        o.origen = "trabajo";
        o.espera = espera;
        o.trabajo = std::move(trabajo);
        cola_.push_back(std::move(o));
    }
    cv_.notify_one();
    return espera;
}

bool Equipos::EsperarResultado(const std::shared_ptr<Espera>& espera, int ms, tuya::Resultado& r) {
    if (!espera)
        return false;
    std::unique_lock<std::mutex> lock(espera->m);
    espera->cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return espera->listo; });
    if (espera->listo)
        r = espera->r;
    return espera->listo;
}

void Equipos::TareaEntrada(void* arg) {
    static_cast<Equipos*>(arg)->Tarea();
    vTaskDelete(nullptr);
}

void Equipos::Tarea() {
    int64_t proxima = AhoraMs() + 30 * 1000;  // primera consulta al rato de arrancar
    while (true) {
        Orden orden;
        bool hay = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const int64_t falta = proxima - AhoraMs();
            if (cola_.empty() && falta > 0)
                cv_.wait_for(lock, std::chrono::milliseconds(falta));
            if (!cola_.empty()) {
                orden = std::move(cola_.front());
                cola_.pop_front();
                hay = true;
            }
        }
        if (hay) {
            Ejecutar(orden);
        } else if (AhoraMs() >= proxima) {
            ConsultarTodos();
            proxima = AhoraMs() + kCadaConsulta;
        }
    }
}

void Equipos::ConsultarTodos() {
    if (Madre::GetInstance().DireccionPagina().empty())
        return;  // sin WiFi: no contar como falla
    for (const auto& reg : Leer()) {
        if (!tuya::Validar(reg.e).empty())
            continue;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!cola_.empty())
                return;  // hay órdenes esperando: primero ésas
            if (AhoraMs() - estados_[reg.e.dev_id].orden_ms < 20000)
                continue;
        }
        Actualizar(reg, tuya::Consultar(reg.e), false, "");
    }
}

void Equipos::Ejecutar(Orden& o) {
    tuya::Resultado r;
    std::string version;
    if (o.trabajo) {
        r = o.trabajo();
        if (o.espera) {
            {
                std::lock_guard<std::mutex> lock(o.espera->m);
                o.espera->r = r;
                o.espera->listo = true;
            }
            o.espera->cv.notify_all();
        }
        return;
    }
    const bool es_orden = o.accion == kPrender || o.accion == kApagar;
    if (o.accion == kDetectar) {
        version = tuya::DetectarVersion(o.reg.e, &r);
    } else if (es_orden) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            estados_[o.reg.e.dev_id].orden_ms = AhoraMs();
        }
        r = tuya::Cambiar(o.reg.e, o.accion == kPrender);
    } else {
        r = tuya::Consultar(o.reg.e);
    }
    ESP_LOGI(TAG, "%s (%s) accion %d: %s %s", o.reg.nombre.c_str(), o.origen.c_str(), o.accion,
             r.ok ? (r.encendido ? "prendido" : "apagado") : "ERROR", r.error.c_str());
    if (o.origen != "prueba")
        Actualizar(o.reg, r, es_orden, o.origen);

    if (es_orden && o.origen == "voz") {
        const bool quedo_bien = r.ok && r.tiene_estado && r.encendido == (o.accion == kPrender);
        const std::string pidio =
            std::string(o.accion == kPrender ? "prender " : "apagar ") + o.reg.nombre;
        if (quedo_bien) {
            Madre::GetInstance().AnotarEvento("🔌 " + HoraActual() + " " +
                                              (o.accion == kPrender ? "prendió " : "apagó ") +
                                              o.reg.nombre + " por voz");
        }
        if (!quedo_bien || (o.reg.avisar && Madre::GetInstance().Avisa("equipos_voz"))) {
            TelegramBot::GetInstance().QueueMessage(
                quedo_bien ? "🗣️ Mamá me pidió " + pidio + ": listo, quedó " +
                                 (r.encendido ? "prendido." : "apagado.")
                           : "⚠️ Mamá me pidió " + pidio + " y no se pudo: " +
                                 (r.error.empty() ? std::string("no cambió") : r.error) + ".");
        }
    }

    if (o.espera) {
        {
            std::lock_guard<std::mutex> lock(o.espera->m);
            o.espera->r = r;
            o.espera->version = version;
            o.espera->listo = true;
        }
        o.espera->cv.notify_all();
    }
}

void Equipos::Actualizar(const Registro& reg, const tuya::Resultado& r, bool por_orden,
                         const std::string& origen) {
    std::string aviso;  // no responde / volvió a responder
    std::string cambio_solo;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Estado& s = estados_[reg.e.dev_id];
        if (r.ok) {
            if (s.avisado_falla)
                aviso = "✅ " + reg.nombre + " volvió a responder.";
            const bool cambio = s.conocido && r.tiene_estado && s.encendido != r.encendido;
            if (cambio && !por_orden && AhoraMs() - s.orden_ms > 30000) {
                cambio_solo = r.encendido
                                  ? "⚡ " + reg.nombre +
                                        " se prendió (no fue desde XC: desde la app o a mano)."
                                  : "⚡ " + reg.nombre +
                                        " se apagó (no fue desde XC: desde la app, a mano "
                                        "o saltó la térmica).";
            }
            if (r.tiene_estado) {
                s.conocido = true;
                s.encendido = r.encendido;
            }
            s.fallas = 0;
            s.avisado_falla = false;
            s.ultimo_ok_ms = AhoraMs();
            s.dps = r.dps;
            s.error.clear();
        } else {
            if (s.fallas++ == 0)
                s.primera_falla_ms = AhoraMs();
            s.error = r.error;
            // Sólo las consultas periódicas cuentan: 3 seguidas y al menos 10 minutos sin
            // respuesta (los cortes cortos no avisan)
            if (origen.empty() && s.fallas >= 3 && !s.avisado_falla &&
                AhoraMs() - s.primera_falla_ms >= 10 * 60 * 1000) {
                s.avisado_falla = true;
                aviso = "⚠️ " + reg.nombre + " no responde hace más de 10 minutos (" + r.error + ").";
            }
        }
    }
    if (!aviso.empty() && reg.avisar && Madre::GetInstance().Avisa("equipos_falla"))
        TelegramBot::GetInstance().QueueMessage(aviso);
    if (!cambio_solo.empty() && reg.avisar && Madre::GetInstance().Avisa("equipos_cambios"))
        TelegramBot::GetInstance().QueueMessage(cambio_solo);
}

// ----------------------------------------------------------------------------
// Textos
// ----------------------------------------------------------------------------
std::string Equipos::TextoEstados(bool para_voz) {
    auto lista = Leer();
    std::string t = TextoAires(para_voz);
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& reg : lista) {
        if (para_voz && !reg.voz)
            continue;
        const Estado& s = estados_[reg.e.dev_id];
        std::string que;
        if (!s.conocido) {
            que = s.error.empty() ? "todavía no sé cómo está" : "no responde";
        } else {
            que = s.encendido ? "prendido" : "apagado";
            if (s.fallas > 0)
                que += ", pero ahora no responde (último dato " + Hace(s.ultimo_ok_ms) + ")";
        }
        if (para_voz) {
            t += "- " + reg.nombre + ": " + que + "\n";
        } else {
            const char* icono = !s.conocido || s.fallas > 0 ? "❔" : (s.encendido ? "🟢" : "⚫");
            t += std::string(icono) + " " + reg.nombre + ": " + que;
            if (s.conocido && s.fallas == 0)
                t += " · " + Hace(s.ultimo_ok_ms);
            if (!s.error.empty())
                t += "\n     (" + s.error + ")";
            t += "\n";
        }
    }
    return t;
}

std::string Equipos::BotonesTelegram() {
    auto lista = Leer();
    cJSON* raiz = cJSON_CreateObject();
    cJSON* filas = cJSON_AddArrayToObject(raiz, "inline_keyboard");
    auto boton = [](cJSON* fila, const std::string& texto, const std::string& dato) {
        cJSON* b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "text", texto.c_str());
        cJSON_AddStringToObject(b, "callback_data", dato.c_str());
        cJSON_AddItemToArray(fila, b);
    };
    BotonesAires(filas);
    for (const auto& reg : lista) {
        if (!tuya::Validar(reg.e).empty())
            continue;
        cJSON* fila = cJSON_CreateArray();
        boton(fila, "🟢 Prender " + reg.nombre, "eq:1:" + reg.e.dev_id);
        boton(fila, "⚫ Apagar", "eq:0:" + reg.e.dev_id);
        cJSON_AddItemToArray(filas, fila);
    }
    cJSON* fila = cJSON_CreateArray();
    boton(fila, "🔄 Actualizar", "eq:ver");
    cJSON_AddItemToArray(filas, fila);
    char* txt = cJSON_PrintUnformatted(raiz);
    std::string s = txt ? txt : "";
    if (txt)
        cJSON_free(txt);
    cJSON_Delete(raiz);
    return s;
}

// ----------------------------------------------------------------------------
// Voz
// ----------------------------------------------------------------------------
bool Equipos::Confirmada(const std::string& clave, bool confirmado) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool vale =
        confirmado && pendiente_ == clave && AhoraMs() - pendiente_ms_ < kConfirmacionVale;
    if (vale) {
        pendiente_.clear();
    } else {
        pendiente_ = clave;
        pendiente_ms_ = AhoraMs();
    }
    return vale;
}

std::string Equipos::Cambiar(const std::string& dicho, bool prender, bool confirmado) {
    auto lista = Leer();
    auto aires = LeerAires();
    if (lista.empty() && aires.empty()) {
        return "No hay ningún equipo registrado para manejar. Decile que no podés hacerlo, que lo "
               "tiene que configurar la familia.";
    }
    std::vector<Candidato> candidatos;
    for (const auto& r : lista)
        candidatos.push_back({r.nombre + " " + r.apodos, r.voz});
    for (const auto& a : aires)
        candidatos.push_back({a.nombre + " " + a.apodos, a.voz});
    const int i = Elegir(candidatos, dicho, true);
    if (i < 0) {
        const int otro = Elegir(candidatos, dicho, false);
        if (otro >= 0) {
            const std::string& nombre =
                otro < (int)lista.size() ? lista[otro].nombre : aires[otro - lista.size()].nombre;
            return nombre +
                   " no se maneja por voz. Decile con amabilidad que eso no lo podés hacer vos y "
                   "que se lo pida a la familia.";
        }
        std::string nombres;
        for (const auto& r : lista) {
            if (r.voz)
                nombres += (nombres.empty() ? "" : ", ") + r.nombre;
        }
        for (const auto& a : aires) {
            if (a.voz)
                nombres += (nombres.empty() ? "" : ", ") + a.nombre;
        }
        if (nombres.empty())
            return "No hay equipos que se manejen por voz. Decile que eso no lo podés hacer.";
        return "No hay ningún equipo que sea \"" + dicho +
               "\" (o hay más de uno parecido). Los que puedo manejar son: " + nombres +
               ". Decíselo y preguntale cuál quiere, usando esos nombres tal cual. No hagas nada "
               "todavía.";
    }
    if (i >= (int)lista.size())
        return CambiarAire(aires[i - lista.size()], prender, confirmado);
    const Registro* reg = &lista[i];
    const std::string accion = prender ? "prender" : "apagar";
    const std::string id = reg->e.dev_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const Estado& s = estados_[id];
        if (s.conocido && s.fallas == 0 && s.encendido == prender &&
            AhoraMs() - s.ultimo_ok_ms < 90000) {
            pendiente_.clear();
            return reg->nombre + " ya está " + (prender ? "prendido" : "apagado") +
                   ". Decíselo en pocas palabras; no hace falta hacer nada.";
        }
    }
    {
        const bool vale = Confirmada("tuya:" + id + (prender ? ":1" : ":0"), confirmado);
        if (reg->confirmar && !vale) {
            return "Todavía NO hiciste nada. Preguntale primero, en una frase corta: \"¿Querés "
                   "que " +
                   accion + " " + reg->nombre + "?\". Nombrá el equipo exactamente así (" +
                   reg->nombre +
                   "), aunque ella lo haya llamado distinto. Si dice que sí, volvé a llamar esta "
                   "herramienta igual pero con confirmed=true. Si dice que no o duda, no hagas "
                   "nada. Si en este mismo pedido ya le preguntaste y te dijo que sí, NO le "
                   "preguntes de nuevo: llamá ya con confirmed=true.";
        }
    }
    auto espera = Encolar(*reg, prender ? kPrender : kApagar, "voz");
    if (!espera)
        return "Estoy ocupado con otros equipos. Decile que pruebe de nuevo en un ratito.";
    tuya::Resultado r;
    // Tope corto: esto corre en la tarea principal. Si tarda más, la tarea igual termina y avisa
    // por Telegram.
    if (!EsperarResultado(espera, 4000, r)) {
        return "Ya le mandé la orden a " + reg->nombre +
               " pero todavía no contestó. Decile que ya lo pediste y "
               "que si no anda, la familia se va a enterar.";
    }
    if (r.ok && r.tiene_estado && r.encendido == prender) {
        return "Listo: " + reg->nombre + " quedó " + (prender ? "prendido" : "apagado") +
               ". Confirmáselo en pocas palabras, nombrándolo exactamente así.";
    }
    return "No pude " + accion + " " + reg->nombre + " (" +
           (r.error.empty() ? "no cambió" : r.error) +
           "). Decile con calma que no se pudo y que ya le avisaste a la familia. No le des "
           "detalles técnicos.";
}

void Equipos::RegistrarHerramientas() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.madre.devices_status",
                "Get whether the household electrical devices that XiaoZhi can control (for "
                "example the air "
                "conditioner) are on or off. Use it when she asks if something is on or off "
                "('¿está prendido el "
                "aire?') or what devices you can control. Answer briefly, in Spanish.",
                PropertyList(), [this](const PropertyList&) -> ReturnValue {
                    std::string t = TextoEstados(true);
                    if (t.empty())
                        return std::string("No hay equipos registrados para manejar.");
                    return "Equipos que podés manejar:\n" + t;
                });

    mcp.AddTool(
        "self.madre.device_switch",
        "Turn a household electrical device on or off (for example the air conditioner: 'prendé el "
        "aire', "
        "'apagá el aire'). 'device' = the device as she named it, in Spanish ('el aire'). 'on' = "
        "true to turn "
        "it on, false to turn it off. As soon as she asks, call it RIGHT AWAY with confirmed=false, "
        "WITHOUT asking her anything before (she must be asked only once): it will tell you "
        "to ask her "
        "('¿Querés que prenda el aire?'). Call it again with confirmed=true ONLY after she clearly "
        "says yes. "
        "Never set confirmed=true on the first call. Then follow the instructions it returns.",
        PropertyList({Property("device", kPropertyTypeString), Property("on", kPropertyTypeBoolean),
                      Property("confirmed", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& props) -> ReturnValue {
            return Cambiar(props["device"].value<std::string>(), props["on"].value<bool>(),
                           props["confirmed"].value<bool>());
        });

    mcp.AddTool(
        "self.madre.ac_temperature",
        "Set the temperature of an air conditioner controlled by XiaoZhi ('poné el aire a 24', "
        "'subí "
        "el aire del dormitorio a 26'). 'device' = the air conditioner as she named it, in "
        "Spanish. "
        "'temperature' = degrees Celsius. 'mode' = 'frio' or 'calor' if she said it, empty if not. "
        "As soon as she asks, call it RIGHT AWAY with confirmed=false, WITHOUT asking her anything "
        "before (she must be asked only once): it will tell you what to ask her. Call it "
        "again "
        "with confirmed=true ONLY after she clearly says yes. Then follow the instructions it "
        "returns.",
        PropertyList({Property("device", kPropertyTypeString),
                      Property("temperature", kPropertyTypeInteger),
                      Property("mode", kPropertyTypeString, std::string("")),
                      Property("confirmed", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& props) -> ReturnValue {
            return TemperaturaAire(
                props["device"].value<std::string>(), props["temperature"].value<int>(),
                props["mode"].value<std::string>(), props["confirmed"].value<bool>());
        });

    mcp.AddTool(
        "self.madre.remote_button",
        "Press a button of a device that XiaoZhi controls with an infrared remote (TV, fan, air "
        "conditioner...), for anything other than just turning it on/off or setting the air "
        "conditioner temperature: 'subí el volumen de la tele', 'poné el canal 5', 'cambiá la "
        "velocidad del ventilador'. 'device' = the device as she named it, in Spanish. 'button' = "
        "the button she wants, in Spanish ('subir volumen', 'canal 5'). As soon as she asks, call it "
        "RIGHT AWAY with confirmed=false, WITHOUT asking her anything before (she must be asked "
        "only once): it will tell you what to ask her. Call it again with confirmed=true ONLY "
        "after she clearly says yes. Then follow the instructions it returns.",
        PropertyList({Property("device", kPropertyTypeString),
                      Property("button", kPropertyTypeString),
                      Property("confirmed", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& props) -> ReturnValue {
            return BotonDispositivo(props["device"].value<std::string>(),
                                    props["button"].value<std::string>(),
                                    props["confirmed"].value<bool>());
        });
}

// ----------------------------------------------------------------------------
// Telegram: /equipos
// ----------------------------------------------------------------------------
void Equipos::RegistrarTelegram() {
    auto& tg = TelegramBot::GetInstance();
    tg.AddAdminCommand(
        [this](const std::string& cmd, const std::string&, std::string& texto, std::string& b) {
            if (cmd != "/equipos")
                return false;
            std::string t = TextoEstados(false);
            if (t.empty()) {  // ni equipos Tuya ni aires
                texto =
                    "No hay equipos registrados. Se agregan en la pestaña Equipos de la página: " +
                    Madre::GetInstance().DireccionPagina();
                return true;
            }
            texto = "🔌 Equipos de la casa\n\n" + t;
            b = BotonesTelegram();
            return true;
        },
        "/equipos - ver y prender o apagar los equipos de la casa (aire, etc.)");

    tg.AddCallbackHandler([this](const std::string& data, std::string& texto, std::string& b) {
        if (data.rfind("ir:", 0) == 0) {  // botón de un aire por infrarrojo
            texto = BotonTelegram(data) + "🔌 Equipos de la casa\n\n" + TextoEstados(false);
            b = BotonesTelegram();
            return true;
        }
        if (data.rfind("eq:", 0) != 0)
            return false;
        auto lista = Leer();
        std::string arriba;
        if (data == "eq:ver") {
            std::vector<std::shared_ptr<Espera>> esperas;
            for (const auto& reg : lista) {
                if (tuya::Validar(reg.e).empty())
                    esperas.push_back(Encolar(reg, kConsultar, "telegram"));
            }
            tuya::Resultado r;
            for (auto& e : esperas)
                EsperarResultado(e, 8000, r);
        } else if (data.size() > 5 && (data[3] == '0' || data[3] == '1') && data[4] == ':') {
            const bool prender = data[3] == '1';
            const std::string id = data.substr(5);
            const Registro* reg = nullptr;
            for (const auto& x : lista) {
                if (x.e.dev_id == id)
                    reg = &x;
            }
            if (reg == nullptr) {
                arriba = "Ese equipo ya no está registrado.\n\n";
            } else {
                tuya::Resultado r;
                if (!EsperarResultado(Encolar(*reg, prender ? kPrender : kApagar, "telegram"),
                                      12000, r)) {
                    arriba = "⏳ " + reg->nombre + " todavía no contestó.\n\n";
                } else if (r.ok && r.tiene_estado && r.encendido == prender) {
                    arriba = "✅ " + reg->nombre + " quedó " +
                             (prender ? "prendido." : "apagado.") + "\n\n";
                } else {
                    arriba =
                        "⚠️ No se pudo: " + (r.error.empty() ? std::string("no cambió") : r.error) +
                        "\n\n";
                }
            }
        }
        texto = arriba + "🔌 Equipos de la casa\n\n" + TextoEstados(false);
        b = BotonesTelegram();
        return true;
    });
}

// ----------------------------------------------------------------------------
// Página web
// ----------------------------------------------------------------------------
void Equipos::RegistrarPaginas(httpd_handle_t servidor) {
    httpd_uri_t estado = {};
    estado.uri = "/api/equipos-estado";
    estado.method = HTTP_GET;
    estado.handler = &Equipos::EstadoHandler;
    httpd_register_uri_handler(servidor, &estado);

    httpd_uri_t accion = {};
    accion.uri = "/api/equipos-accion";
    accion.method = HTTP_POST;
    accion.handler = &Equipos::AccionHandler;
    httpd_register_uri_handler(servidor, &accion);

    httpd_uri_t buscar = {};
    buscar.uri = "/api/equipos-buscar";
    buscar.method = HTTP_GET;
    buscar.handler = &Equipos::BuscarHandler;
    httpd_register_uri_handler(servidor, &buscar);

    const struct {
        const char* uri;
        httpd_method_t metodo;
        esp_err_t (*handler)(httpd_req_t*);
    } kIr[] = {
        {"/api/ir-estado", HTTP_GET, &Equipos::IrEstadoHandler},
        {"/api/ir-buscar", HTTP_GET, &Equipos::IrBuscarHandler},
        {"/api/ir-aprender", HTTP_POST, &Equipos::IrAprenderHandler},
        {"/api/ir-enviar", HTTP_POST, &Equipos::IrEnviarHandler},
        {"/api/ir-borrar", HTTP_POST, &Equipos::IrBorrarHandler},
    };
    for (const auto& x : kIr) {
        httpd_uri_t u = {};
        u.uri = x.uri;
        u.method = x.metodo;
        u.handler = x.handler;
        httpd_register_uri_handler(servidor, &u);
    }
}

int Equipos::EstadoHandler(httpd_req_t* req) {
    auto& m = GetInstance();
    auto lista = m.Leer();
    cJSON* raiz = cJSON_CreateArray();
    {
        std::lock_guard<std::mutex> lock(m.mutex_);
        for (const auto& reg : lista) {
            const Estado& s = m.estados_[reg.e.dev_id];
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "devId", reg.e.dev_id.c_str());
            cJSON_AddBoolToObject(o, "conocido", s.conocido);
            cJSON_AddBoolToObject(o, "encendido", s.encendido);
            cJSON_AddBoolToObject(o, "responde", s.fallas == 0 && s.ultimo_ok_ms > 0);
            cJSON_AddNumberToObject(
                o, "hace", s.ultimo_ok_ms > 0 ? (double)((AhoraMs() - s.ultimo_ok_ms) / 1000) : -1);
            cJSON_AddStringToObject(o, "error", s.error.c_str());
            cJSON_AddStringToObject(o, "dps", s.dps.c_str());
            cJSON_AddItemToArray(raiz, o);
        }
    }
    return ResponderJson(req, raiz);
}

// {"accion":"estado|prender|apagar|detectar","equipo":{devId, ip, clave, version, dp}}
// Lo que falte (por ejemplo la clave) se toma del equipo guardado con ese ID.
int Equipos::AccionHandler(httpd_req_t* req) {
    auto& m = GetInstance();
    std::string cuerpo;
    if (!LeerCuerpo(req, cuerpo, 2048)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Datos vacíos o demasiado grandes");
        return ESP_FAIL;
    }
    cJSON* pedido = cJSON_Parse(cuerpo.c_str());
    const std::string accion = Texto(pedido, "accion");
    const cJSON* eq = cJSON_GetObjectItemCaseSensitive(pedido, "equipo");
    const std::string id = Texto(eq, "devId");

    Registro reg;
    bool guardado = false;
    for (const auto& x : m.Leer()) {
        if (x.e.dev_id == id) {
            reg = x;
            guardado = true;
        }
    }
    Registro nuevo;
    if (Convertir(eq, nuevo)) {
        reg.e.dev_id = nuevo.e.dev_id;
        if (!nuevo.e.ip.empty())
            reg.e.ip = nuevo.e.ip;
        if (!nuevo.e.clave.empty())
            reg.e.clave = nuevo.e.clave;
        if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(eq, "version")))
            reg.e.version = nuevo.e.version;
        if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(eq, "dp")))
            reg.e.dp = nuevo.e.dp;
        if (!guardado)
            reg.nombre = nuevo.nombre;
    }
    cJSON_Delete(pedido);

    int que;
    if (accion == "estado")
        que = kConsultar;
    else if (accion == "prender")
        que = kPrender;
    else if (accion == "apagar")
        que = kApagar;
    else if (accion == "detectar")
        que = kDetectar;
    else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Acción desconocida");
        return ESP_FAIL;
    }

    cJSON* resp = cJSON_CreateObject();
    tuya::Equipo prueba = reg.e;
    if (que == kDetectar)
        prueba.version = "3.4";
    std::string error = tuya::Validar(prueba);
    if (!error.empty()) {
        cJSON_AddBoolToObject(resp, "ok", false);
        cJSON_AddStringToObject(resp, "error", error.c_str());
        return ResponderJson(req, resp);
    }
    // Si los datos son los guardados, el resultado actualiza el estado; si no, es sólo una prueba
    auto espera = m.Encolar(reg, que, guardado ? "página" : "prueba");
    tuya::Resultado r;
    if (!EsperarResultado(espera, que == kDetectar ? 40000 : 20000, r)) {
        r.ok = false;
        r.error = espera ? "no contestó a tiempo" : "hay muchas órdenes en espera, probá de nuevo";
    }
    cJSON_AddBoolToObject(resp, "ok", r.ok);
    cJSON_AddBoolToObject(resp, "tieneEstado", r.tiene_estado);
    cJSON_AddBoolToObject(resp, "encendido", r.encendido);
    cJSON_AddStringToObject(resp, "dps", r.dps.c_str());
    cJSON_AddStringToObject(resp, "error", r.error.c_str());
    if (espera && que == kDetectar) {
        std::lock_guard<std::mutex> lock(espera->m);
        cJSON_AddStringToObject(resp, "version", espera->version.c_str());
    }
    return ResponderJson(req, resp);
}

int Equipos::BuscarHandler(httpd_req_t* req) {
    auto encontrados = tuya::Buscar(6000);
    cJSON* raiz = cJSON_CreateArray();
    for (const auto& f : encontrados) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "devId", f.dev_id.c_str());
        cJSON_AddStringToObject(o, "ip", f.ip.c_str());
        cJSON_AddStringToObject(o, "version", f.version.c_str());
        cJSON_AddItemToArray(raiz, o);
    }
    return ResponderJson(req, raiz);
}
