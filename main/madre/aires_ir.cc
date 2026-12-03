// Aires por infrarrojo: un Broadlink hace de control remoto. Ver equipos.h.
//
// XC no puede ver el aire: sólo sabe la última orden que mandó. Si el aire tiene una térmica Tuya
// asociada y está cortada, antes de prenderlo le da corriente y espera unos segundos.

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_random.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

#include <cstdio>
#include <cstring>

#include "equipos.h"
#include "equipos_aux.h"
#include "madre.h"
#include "telegram_bot.h"

#define TAG "AiresIR"

using namespace eqaux;

namespace {

constexpr const char* kEspacioCodigos = "madreir";
constexpr size_t kMaxAires = 6;
constexpr size_t kMaxBotones = 24;
constexpr size_t kMaxCodigo = 2048;
constexpr int kEsperaCorrienteMs = 5000;  // lo que tarda la placa del aire en despertar

bool IdValido(const std::string& id) {
    if (id.empty() || id.size() > 15)
        return false;
    for (char c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return false;
    }
    return true;
}

std::string TextoModo(const std::string& modo) { return modo == "calor" ? "calor" : "frío"; }

}  // namespace

// ----------------------------------------------------------------------------
// Datos
// ----------------------------------------------------------------------------
std::vector<Equipos::Aire> Equipos::LeerAires(std::vector<Remoto>* remotos) {
    std::vector<Aire> aires;
    cJSON* raiz = cJSON_Parse(Madre::GetInstance().GetSeccion("controles").c_str());
    const cJSON* item;
    if (remotos) {
        remotos->clear();
        cJSON_ArrayForEach (item, cJSON_GetObjectItemCaseSensitive(raiz, "remotos")) {
            Remoto r;
            r.nombre = Texto(item, "nombre");
            r.c.ip = Texto(item, "ip");
            r.c.mac = Texto(item, "mac");
            const cJSON* tipo = cJSON_GetObjectItemCaseSensitive(item, "tipo");
            r.c.devtype = cJSON_IsNumber(tipo) ? tipo->valueint : 0;
            if (!r.c.mac.empty() && remotos->size() < 6)
                remotos->push_back(r);
        }
    }
    cJSON_ArrayForEach (item, cJSON_GetObjectItemCaseSensitive(raiz, "aires")) {
        Aire a;
        a.id = Texto(item, "id");
        a.tipo = Texto(item, "tipo");
        if (a.tipo.empty())
            a.tipo = "aire";
        a.nombre = Texto(item, "nombre");
        a.apodos = Texto(item, "apodos");
        a.remoto = Texto(item, "remoto");
        a.termica = Texto(item, "termica");
        a.voz = Booleano(item, "voz", true);
        a.confirmar = Booleano(item, "confirmar", true);
        a.avisar = Booleano(item, "avisar", true);
        const cJSON* b;
        cJSON_ArrayForEach (b, cJSON_GetObjectItemCaseSensitive(item, "botones")) {
            Boton x;
            x.id = Texto(b, "id");
            x.que = Texto(b, "que");
            x.nombre = Texto(b, "nombre");
            x.modo = Texto(b, "modo");
            const cJSON* t = cJSON_GetObjectItemCaseSensitive(b, "temp");
            x.temp = cJSON_IsNumber(t) ? t->valueint : 0;
            if (IdValido(x.id) && a.botones.size() < kMaxBotones)
                a.botones.push_back(x);
        }
        if (!a.id.empty() && !a.nombre.empty() && aires.size() < kMaxAires)
            aires.push_back(std::move(a));
    }
    cJSON_Delete(raiz);
    return aires;
}

// Lo que pasó al mandar el botón, para poner después del nombre: "Aire del comedor quedó apagado"
std::string Equipos::DescribirBoton(const Boton& b) {
    if (b.que == "apagar")
        return "quedó apagado";
    if (b.que == "temp")
        return "quedó prendido en " + TextoModo(b.modo) + " a " + std::to_string(b.temp) + "°";
    if (b.que == "otro")
        return "recibió el botón «" + b.nombre + "»";
    return "quedó prendido";
}

bool Equipos::LeerCodigo(const std::string& id, std::vector<uint8_t>& codigo) {
    if (!IdValido(id))
        return false;
    nvs_handle_t h;
    if (nvs_open_from_partition(Madre::GetInstance().Particion().c_str(), kEspacioCodigos,
                                NVS_READONLY, &h) != ESP_OK)
        return false;
    size_t largo = 0;
    bool ok =
        nvs_get_blob(h, id.c_str(), nullptr, &largo) == ESP_OK && largo > 0 && largo <= kMaxCodigo;
    if (ok) {
        codigo.resize(largo);
        ok = nvs_get_blob(h, id.c_str(), codigo.data(), &largo) == ESP_OK;
    }
    nvs_close(h);
    return ok;
}

bool Equipos::GuardarCodigo(const std::string& id, const std::vector<uint8_t>& codigo) {
    if (!IdValido(id) || codigo.empty() || codigo.size() > kMaxCodigo)
        return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition(Madre::GetInstance().Particion().c_str(),
                                            kEspacioCodigos, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, id.c_str(), codigo.data(), codigo.size());
        if (err == ESP_OK)
            err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK)
        ESP_LOGE(TAG, "No se pudo guardar el código %s: %s", id.c_str(), esp_err_to_name(err));
    return err == ESP_OK;
}

void Equipos::BorrarCodigo(const std::string& id) {
    if (!IdValido(id))
        return;
    nvs_handle_t h;
    if (nvs_open_from_partition(Madre::GetInstance().Particion().c_str(), kEspacioCodigos,
                                NVS_READWRITE, &h) != ESP_OK)
        return;
    if (nvs_erase_key(h, id.c_str()) == ESP_OK)
        nvs_commit(h);
    nvs_close(h);
}

int Equipos::EspacioLibre() {
    nvs_stats_t st;
    if (nvs_get_stats(Madre::GetInstance().Particion().c_str(), &st) != ESP_OK)
        return -1;
    return (int)st.free_entries * 32;  // cada entrada de NVS ocupa 32 bytes
}

// ----------------------------------------------------------------------------
// Mandar un botón (en la tarea de equipos)
// ----------------------------------------------------------------------------
std::shared_ptr<Equipos::Espera> Equipos::EncolarBoton(const Aire& aire, const Boton& boton,
                                                       const std::string& origen) {
    return EncolarTrabajo(
        [this, aire, boton, origen]() { return HacerBoton(aire, boton, origen); });
}

tuya::Resultado Equipos::HacerBoton(const Aire& aire, const Boton& boton,
                                    const std::string& origen) {
    tuya::Resultado r;
    std::vector<Remoto> remotos;
    LeerAires(&remotos);
    const Remoto* remoto = nullptr;
    for (const auto& x : remotos) {
        if (x.c.mac == aire.remoto)
            remoto = &x;
    }

    std::vector<uint8_t> codigo;
    if (remoto == nullptr) {
        r.error = "no tiene un Broadlink asignado";
    } else if (!LeerCodigo(boton.id, codigo)) {
        r.error = "ese botón no está aprendido";
    }

    // Si hay que prenderlo y la térmica está cortada, primero darle corriente
    if (r.error.empty() && (boton.que == "encender" || boton.que == "temp") &&
        !aire.termica.empty()) {
        for (const auto& reg : Leer()) {
            if (reg.e.dev_id != aire.termica || !tuya::Validar(reg.e).empty())
                continue;
            bool con_corriente;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const Estado& s = estados_[reg.e.dev_id];
                con_corriente = s.conocido && s.encendido && s.fallas == 0;
            }
            if (con_corriente)
                break;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                estados_[reg.e.dev_id].orden_ms = AhoraMs();
            }
            tuya::Resultado t = tuya::Cambiar(reg.e, true);
            Actualizar(reg, t, true, origen);
            if (!(t.ok && t.tiene_estado && t.encendido)) {
                r.error = "no pude darle corriente con " + reg.nombre + " (" +
                          (t.error.empty() ? std::string("no cambió") : t.error) + ")";
            } else {
                ESP_LOGI(TAG, "%s: di corriente con %s, espero que arranque", aire.nombre.c_str(),
                         reg.nombre.c_str());
                vTaskDelay(pdMS_TO_TICKS(kEsperaCorrienteMs));
            }
            break;
        }
    }

    if (r.error.empty())
        r.error = broadlink::Enviar(remoto->c, codigo);
    r.ok = r.error.empty();
    r.tiene_estado = r.ok;
    r.encendido = boton.que != "apagar";
    ESP_LOGI(TAG, "%s (%s): %s %s", aire.nombre.c_str(), origen.c_str(),
             DescribirBoton(boton).c_str(), r.ok ? "OK" : r.error.c_str());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EstadoAire& e = estados_aire_[aire.id];
        if (r.ok) {
            e.ultimo = DescribirBoton(boton);
            e.ms = AhoraMs();
            e.error.clear();
        } else {
            e.error = r.error;
        }
    }

    if (origen == "voz") {
        const std::string que = aire.nombre + " " + DescribirBoton(boton);
        if (r.ok)
            Madre::GetInstance().AnotarEvento("🎛️ " + HoraActual() + " " + que + " (por voz)");
        if (!r.ok) {
            TelegramBot::GetInstance().QueueMessage("⚠️ Mamá me pidió algo con " + aire.nombre +
                                                    " y no se pudo: " + r.error + ".");
        } else if (aire.avisar && Madre::GetInstance().Avisa("equipos_voz")) {
            TelegramBot::GetInstance().QueueMessage("🗣️ Mamá me lo pidió por voz: " + que + ".");
        }
    }
    return r;
}

// ----------------------------------------------------------------------------
// Voz
// ----------------------------------------------------------------------------
std::string Equipos::UsarBoton(const Aire& aire, const Boton& boton, bool confirmado,
                               const std::string& pregunta, const std::string& hecho) {
    if (aire.confirmar && !Confirmada("ir:" + aire.id + ":" + boton.id, confirmado)) {
        return "Todavía NO hiciste nada. Preguntale primero, en una frase corta: \"" + pregunta +
               "\". Nombrá el equipo exactamente así (" + aire.nombre +
               "), aunque ella lo haya llamado distinto. Si dice que sí, volvé a llamar esta "
               "herramienta igual pero con confirmed=true. Si dice que no o duda, no hagas nada. "
               "Si en este mismo pedido ya le preguntaste y te dijo que sí, NO le preguntes de "
               "nuevo: llamá ya con confirmed=true.";
    }
    auto espera = EncolarBoton(aire, boton, "voz");
    if (!espera)
        return "Estoy ocupado con otros equipos. Decile que pruebe de nuevo en un ratito.";
    tuya::Resultado r;
    // Tope corto: esto corre en la tarea principal. Si hay que darle corriente tarda más; la tarea
    // igual termina y avisa por Telegram.
    if (!EsperarResultado(espera, 4000, r)) {
        return "Ya lo estoy haciendo, pero tarda unos segundos porque primero le doy corriente a " +
               aire.nombre + ". Decíselo en pocas palabras.";
    }
    if (r.ok) {
        return "Listo: " + hecho +
               ". Confirmáselo en pocas palabras, nombrándolo así: " + aire.nombre +
               ". Si te pregunta, vos mandás la orden como un control remoto y no podés ver el "
               "equipo.";
    }
    return "No pude hacerlo (" + r.error +
           "). Decile con calma que no se pudo y que ya le avisaste a la familia. No le des "
           "detalles técnicos.";
}

std::string Equipos::CambiarAire(const Aire& aire, bool prender, bool confirmado) {
    const Boton* boton = nullptr;
    for (const auto& b : aire.botones) {
        if (b.que == (prender ? "encender" : "apagar"))
            boton = &b;
    }
    // Sin botón "encender": cualquier temperatura también lo prende (preferir frío 24°)
    if (boton == nullptr && prender) {
        for (const auto& b : aire.botones) {
            if (b.que == "temp" && (boton == nullptr || (b.temp == 24 && b.modo != "calor")))
                boton = &b;
        }
    }
    if (boton == nullptr) {
        return aire.nombre + " todavía no tiene aprendido el botón para " +
               (prender ? "prender" : "apagar") +
               ". Decile que eso no lo podés hacer y que se lo pida a la familia.";
    }
    const std::string pregunta =
        std::string("¿Querés que ") + (prender ? "prenda " : "apague ") + aire.nombre + "?";
    return UsarBoton(aire, *boton, confirmado, pregunta,
                     aire.nombre + " " + DescribirBoton(*boton));
}

std::string Equipos::TemperaturaAire(const std::string& dicho, int temp, const std::string& modo,
                                     bool confirmado) {
    auto aires = LeerAires();
    if (aires.empty()) {
        return "No hay ningún aire registrado para manejar con control remoto. Decile que eso no "
               "lo podés hacer.";
    }
    std::vector<Candidato> candidatos;
    for (const auto& a : aires)
        candidatos.push_back({a.nombre + " " + a.apodos, a.voz});
    const int i = Elegir(candidatos, dicho, true);
    if (i < 0) {
        std::string nombres;
        for (const auto& a : aires) {
            if (a.voz)
                nombres += (nombres.empty() ? "" : ", ") + a.nombre;
        }
        if (nombres.empty())
            return "No hay aires que se manejen por voz. Decile que eso no lo podés hacer.";
        return "No sé bien cuál aire es. Los que puedo manejar son: " + nombres +
               ". Preguntale cuál, usando esos nombres tal cual. No hagas nada todavía.";
    }
    const Aire& aire = aires[i];
    const std::string m = Normalizar(modo);
    const std::string pedido_modo = m.find("cal") != std::string::npos
                                        ? "calor"
                                        : (m.find("fr") != std::string::npos ? "frio" : "");

    const Boton* boton = nullptr;
    std::string hay;
    for (const auto& b : aire.botones) {
        if (b.que != "temp")
            continue;
        hay += (hay.empty() ? "" : ", ") + TextoModo(b.modo) + " " + std::to_string(b.temp) + "°";
        if (b.temp != temp || (!pedido_modo.empty() && b.modo != pedido_modo))
            continue;
        if (boton == nullptr || (pedido_modo.empty() && b.modo != "calor"))
            boton = &b;
    }
    if (boton == nullptr) {
        if (hay.empty()) {
            return aire.nombre +
                   " todavía no tiene temperaturas aprendidas. Decile que eso no lo podés hacer y "
                   "que se lo pida a la familia.";
        }
        return "Para " + aire.nombre +
               " no tengo aprendida esa temperatura. Las que puedo poner "
               "son: " +
               hay + ". Decíselo y preguntale cuál quiere. No hagas nada todavía.";
    }
    const std::string pregunta = "¿Querés que ponga " + aire.nombre + " en " +
                                 TextoModo(boton->modo) + " a " + std::to_string(boton->temp) +
                                 " grados?";
    return UsarBoton(aire, *boton, confirmado, pregunta,
                     aire.nombre + " " + DescribirBoton(*boton));
}

// Un botón cualquiera de un dispositivo ("subí el volumen de la tele", "poné el canal 5")
std::string Equipos::BotonDispositivo(const std::string& dicho, const std::string& boton,
                                      bool confirmado) {
    auto aires = LeerAires();
    std::vector<Candidato> candidatos;
    for (const auto& a : aires)
        candidatos.push_back({a.nombre + " " + a.apodos, a.voz});
    const int i = Elegir(candidatos, dicho, true);
    if (i < 0) {
        std::string nombres;
        for (const auto& a : aires) {
            if (a.voz)
                nombres += (nombres.empty() ? "" : ", ") + a.nombre;
        }
        if (nombres.empty())
            return "No hay equipos con control remoto que se manejen por voz. Decile que eso no "
                   "lo podés hacer.";
        return "No sé bien cuál equipo es. Los que puedo manejar son: " + nombres +
               ". Preguntale cuál, usando esos nombres tal cual. No hagas nada todavía.";
    }
    const Aire& a = aires[i];
    std::vector<Candidato> nombres_botones;
    std::string hay;
    for (const auto& b : a.botones) {
        std::string n;
        if (b.que == "otro")
            n = b.nombre;
        else if (b.que == "temp")
            n = TextoModo(b.modo) + " " + std::to_string(b.temp);
        else
            n = b.que == "apagar" ? "apagar" : "prender encender";
        nombres_botones.push_back({n, true});
        hay += (hay.empty() ? "" : ", ") +
               (b.que == "otro"   ? b.nombre
                : b.que == "temp" ? TextoModo(b.modo) + " " + std::to_string(b.temp) + "°"
                                  : b.que);
    }
    const int k = Elegir(nombres_botones, boton, false);
    if (k < 0) {
        return "No encontré ese botón en " + a.nombre +
               ". Los que tengo aprendidos son: " + (hay.empty() ? std::string("ninguno") : hay) +
               ". Decíselo y preguntale cuál quiere. No hagas nada todavía.";
    }
    const Boton& b = a.botones[k];
    std::string pregunta;
    if (b.que == "otro")
        pregunta = "¿Querés que apriete «" + b.nombre + "» en " + a.nombre + "?";
    else if (b.que == "apagar")
        pregunta = "¿Querés que apague " + a.nombre + "?";
    else if (b.que == "temp")
        pregunta = "¿Querés que ponga " + a.nombre + " en " + TextoModo(b.modo) + " a " +
                   std::to_string(b.temp) + " grados?";
    else
        pregunta = "¿Querés que prenda " + a.nombre + "?";
    return UsarBoton(a, b, confirmado, pregunta, a.nombre + " " + DescribirBoton(b));
}

// ----------------------------------------------------------------------------
// Textos y Telegram
// ----------------------------------------------------------------------------
std::string Equipos::TextoAires(bool para_voz) {
    auto aires = LeerAires();
    std::string t;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& a : aires) {
        if (para_voz && !a.voz)
            continue;
        const EstadoAire& e = estados_aire_[a.id];
        std::string que = e.ms == 0 ? "todavía no le mandé ninguna orden"
                                    : "lo último que hice: " + e.ultimo + " (" + Hace(e.ms) + ")";
        if (!e.error.empty())
            que += ", pero la última orden falló (" + e.error + ")";
        if (!a.termica.empty()) {
            auto it = estados_.find(a.termica);
            if (it != estados_.end() && it->second.conocido && it->second.fallas == 0 &&
                !it->second.encendido)
                que += ". La térmica está cortada: no tiene corriente";
        }
        if (para_voz) {
            t += "- " + a.nombre + ": " + que +
                 " (no puedo ver el aire: si alguien usó el control, puede estar distinto)\n";
        } else {
            const char* icono = a.tipo == "tv"           ? "📺 "
                                : a.tipo == "ventilador" ? "🌀 "
                                : a.tipo == "aire"       ? "❄️ "
                                                         : "🎛️ ";
            t += icono + a.nombre + ": " + que + "\n";
        }
    }
    return t;
}

void Equipos::BotonesAires(cJSON* filas) {
    auto boton = [](cJSON* fila, const std::string& texto, const std::string& dato) {
        cJSON* b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "text", texto.c_str());
        cJSON_AddStringToObject(b, "callback_data", dato.c_str());
        cJSON_AddItemToArray(fila, b);
    };
    for (const auto& a : LeerAires()) {
        if (a.remoto.empty())
            continue;
        cJSON* fila = cJSON_CreateArray();
        cJSON* temps = cJSON_CreateArray();
        int n_temps = 0;
        for (const auto& b : a.botones) {
            const std::string dato = "ir:" + a.id + ":" + b.id;
            if (b.que == "encender")
                boton(fila, "🟢 Prender " + a.nombre, dato);
            else if (b.que == "apagar")
                boton(fila, "⚫ Apagar " + a.nombre, dato);
            else if (b.que == "otro" && n_temps++ < 6)
                boton(temps, b.nombre, dato);
            else if (b.que == "temp" && n_temps++ < 6)
                boton(temps,
                      std::string(b.modo == "calor" ? "🔥 " : "❄️ ") + std::to_string(b.temp) + "°",
                      dato);
        }
        if (cJSON_GetArraySize(fila) > 0)
            cJSON_AddItemToArray(filas, fila);
        else
            cJSON_Delete(fila);
        if (n_temps > 0)
            cJSON_AddItemToArray(filas, temps);
        else
            cJSON_Delete(temps);
    }
}

// "ir:<aire>:<botón>" -> manda el botón y devuelve una línea con lo que pasó
std::string Equipos::BotonTelegram(const std::string& data) {
    const size_t sep = data.find(':', 3);
    if (sep == std::string::npos)
        return "";
    const std::string id_aire = data.substr(3, sep - 3);
    const std::string id_boton = data.substr(sep + 1);
    for (const auto& a : LeerAires()) {
        if (a.id != id_aire)
            continue;
        for (const auto& b : a.botones) {
            if (b.id != id_boton)
                continue;
            tuya::Resultado r;
            if (!EsperarResultado(EncolarBoton(a, b, "telegram"), 15000, r))
                return "⏳ " + a.nombre + ": todavía no terminó.\n\n";
            if (r.ok)
                return "✅ " + a.nombre + " " + DescribirBoton(b) + ".\n\n";
            return "⚠️ " + a.nombre + ": no se pudo (" + r.error + ").\n\n";
        }
    }
    return "Ese botón ya no está registrado.\n\n";
}

// ----------------------------------------------------------------------------
// Página web
// ----------------------------------------------------------------------------
namespace {

bool LeerControl(const cJSON* o, broadlink::Control& c) {
    c.ip = Texto(o, "ip");
    c.mac = Texto(o, "mac");
    const cJSON* tipo = cJSON_GetObjectItemCaseSensitive(o, "tipo");
    c.devtype = cJSON_IsNumber(tipo) ? tipo->valueint : 0;
    return broadlink::Validar(c).empty();
}

int Error(httpd_req_t* req, const std::string& error) {
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON_AddStringToObject(r, "error", error.c_str());
    return ResponderJson(req, r);
}

}  // namespace

int Equipos::IrEstadoHandler(httpd_req_t* req) {
    auto& m = GetInstance();
    auto aires = m.LeerAires();
    cJSON* raiz = cJSON_CreateObject();
    cJSON* lista = cJSON_AddArrayToObject(raiz, "aires");
    {
        std::lock_guard<std::mutex> lock(m.mutex_);
        for (const auto& a : aires) {
            const EstadoAire& e = m.estados_aire_[a.id];
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", a.id.c_str());
            cJSON_AddStringToObject(o, "ultimo", e.ultimo.c_str());
            cJSON_AddNumberToObject(o, "hace", e.ms > 0 ? (double)((AhoraMs() - e.ms) / 1000) : -1);
            cJSON_AddStringToObject(o, "error", e.error.c_str());
            cJSON_AddItemToArray(lista, o);
        }
    }
    cJSON_AddNumberToObject(raiz, "libre", EspacioLibre());
    return ResponderJson(req, raiz);
}

int Equipos::IrBuscarHandler(httpd_req_t* req) {
    cJSON* raiz = cJSON_CreateArray();
    // /api/ir-buscar?ip=192.168.0.67 pregunta sólo a esa IP
    char consulta[64] = {}, ip[20] = {};
    if (httpd_req_get_url_query_str(req, consulta, sizeof(consulta)) == ESP_OK)
        httpd_query_key_value(consulta, "ip", ip, sizeof(ip));
    for (const auto& f : broadlink::Buscar(ip[0] ? 2500 : 4000, ip)) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "nombre", f.nombre.c_str());
        cJSON_AddStringToObject(o, "modelo", f.modelo.c_str());
        cJSON_AddStringToObject(o, "ip", f.control.ip.c_str());
        cJSON_AddStringToObject(o, "mac", f.control.mac.c_str());
        cJSON_AddNumberToObject(o, "tipo", f.control.devtype);
        cJSON_AddBoolToObject(o, "bloqueado", f.bloqueado);
        cJSON_AddItemToArray(raiz, o);
    }
    return ResponderJson(req, raiz);
}

// {"remoto":{ip, mac, tipo}} -> pone el Broadlink a aprender (hasta 25 s) y guarda el código
int Equipos::IrAprenderHandler(httpd_req_t* req) {
    std::string cuerpo;
    if (!LeerCuerpo(req, cuerpo, 1024))
        return Error(req, "pedido vacío");
    cJSON* pedido = cJSON_Parse(cuerpo.c_str());
    broadlink::Control c;
    const bool valido = LeerControl(cJSON_GetObjectItemCaseSensitive(pedido, "remoto"), c);
    cJSON_Delete(pedido);
    if (!valido)
        return Error(req, broadlink::Validar(c));
    if (EspacioLibre() >= 0 && EspacioLibre() < 4096)
        return Error(req, "no queda lugar para guardar más botones (borrá alguno que no uses)");

    std::vector<uint8_t> codigo;
    std::string error = broadlink::Aprender(c, 25000, codigo);
    if (!error.empty())
        return Error(req, error);
    if (codigo.size() > kMaxCodigo)
        return Error(req, "la señal es demasiado larga para guardarla");
    char id[12];
    snprintf(id, sizeof(id), "b%08lx", (unsigned long)esp_random());
    if (!GuardarCodigo(id, codigo))
        return Error(req, "no se pudo guardar el botón (¿falta lugar?)");
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddStringToObject(r, "id", id);
    cJSON_AddNumberToObject(r, "bytes", codigo.size());
    cJSON_AddNumberToObject(r, "libre", EspacioLibre());
    return ResponderJson(req, r);
}

// {"remoto":{ip, mac, tipo}, "id":"b1234abcd"} -> manda ese botón (para probarlo)
int Equipos::IrEnviarHandler(httpd_req_t* req) {
    std::string cuerpo;
    if (!LeerCuerpo(req, cuerpo, 1024))
        return Error(req, "pedido vacío");
    cJSON* pedido = cJSON_Parse(cuerpo.c_str());
    broadlink::Control c;
    const bool valido = LeerControl(cJSON_GetObjectItemCaseSensitive(pedido, "remoto"), c);
    const std::string id = Texto(pedido, "id");
    cJSON_Delete(pedido);
    if (!valido)
        return Error(req, broadlink::Validar(c));
    std::vector<uint8_t> codigo;
    if (!LeerCodigo(id, codigo))
        return Error(req, "ese botón no está aprendido");
    std::string error = broadlink::Enviar(c, codigo);
    if (!error.empty())
        return Error(req, error);
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    return ResponderJson(req, r);
}

// {"ids":["b1234abcd", ...]} -> borra esos códigos (al borrar botones o aires en la página)
int Equipos::IrBorrarHandler(httpd_req_t* req) {
    std::string cuerpo;
    if (!LeerCuerpo(req, cuerpo, 2048))
        return Error(req, "pedido vacío");
    cJSON* pedido = cJSON_Parse(cuerpo.c_str());
    const cJSON* id;
    cJSON_ArrayForEach (id, cJSON_GetObjectItemCaseSensitive(pedido, "ids")) {
        if (cJSON_IsString(id))
            BorrarCodigo(id->valuestring);
    }
    cJSON_Delete(pedido);
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddNumberToObject(r, "libre", EspacioLibre());
    return ResponderJson(req, r);
}
