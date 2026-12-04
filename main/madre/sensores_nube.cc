// Sensores de movimiento leídos desde la nube de Tuya. Ver sensores_nube.h.

#include "sensores_nube.h"

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <psa/crypto.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "board.h"
#include "equipos_aux.h"
#include "http.h"
#include "madre.h"
#include "network_interface.h"
#include "telegram_bot.h"

#define TAG "Sensores"

using namespace eqaux;

namespace {

constexpr size_t kMaxSensores = 6;
constexpr size_t kRecientes = 8;
constexpr int kTareaPila = 10240;  // HTTPS (mbedtls) necesita bastante pila
// sha256 de un cuerpo vacío (todos los pedidos son GET)
constexpr const char* kSha256Vacio =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

bool RelojEnHora() { return time(nullptr) > 1700000000; }

int64_t AhoraMundialMs() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

std::string Host(const std::string& region) {
    if (region == "eu")
        return "openapi.tuyaeu.com";
    if (region == "eu-w")
        return "openapi-weaz.tuyaeu.com";
    if (region == "us-e")
        return "openapi-ueaz.tuyaus.com";
    if (region == "in")
        return "openapi.tuyain.com";
    if (region == "cn")
        return "openapi.tuyacn.com";
    if (region == "sg")
        return "openapi-sg.iotbing.com";
    return "openapi.tuyaus.com";  // "us" (Western America)
}

std::string Hex(const uint8_t* d, size_t n, bool mayusculas) {
    static const char* const kMin = "0123456789abcdef";
    static const char* const kMay = "0123456789ABCDEF";
    const char* t = mayusculas ? kMay : kMin;
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        s += t[d[i] >> 4];
        s += t[d[i] & 15];
    }
    return s;
}

// HMAC-SHA256 en hexadecimal (mayúsculas), como pide Tuya. "" si falla.
std::string Firmar(const std::string& secreto, const std::string& texto) {
    if (secreto.empty() || psa_crypto_init() != PSA_SUCCESS)
        return "";
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&a, secreto.size() * 8);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_key_id_t id = 0;
    psa_status_t s = psa_import_key(&a, (const uint8_t*)secreto.data(), secreto.size(), &id);
    psa_reset_key_attributes(&a);
    if (s != PSA_SUCCESS)
        return "";
    uint8_t mac[32];
    size_t l = 0;
    s = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), (const uint8_t*)texto.data(),
                        texto.size(), mac, sizeof(mac), &l);
    psa_destroy_key(id);
    return s == PSA_SUCCESS && l == 32 ? Hex(mac, 32, true) : "";
}

// "22:00" -> minutos del día; -1 si no es una hora
int Minutos(const std::string& hhmm) {
    int h, m;
    if (sscanf(hhmm.c_str(), "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59)
        return -1;
    return h * 60 + m;
}

std::string HoraDe(int64_t mundial_ms) {
    time_t t = mundial_ms / 1000;
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
    return buf;
}

std::string HaceMundial(int64_t mundial_ms) {
    int64_t min = (AhoraMundialMs() - mundial_ms) / 60000;
    if (min < 1)
        return "recién";
    if (min < 60)
        return "hace " + std::to_string(min) + " min";
    if (min < 24 * 60)
        return "hace " + std::to_string(min / 60) + " h";
    return "hace " + std::to_string(min / (24 * 60)) + " días";
}

// "22", "22:00", "7:30" -> "22:00", "07:30"; vacío si no es una hora
std::string HoraTexto(const char* s) {
    int h = -1, m = 0;
    char extra = 0;
    if (sscanf(s, "%d:%d%c", &h, &m, &extra) < 1 || extra != 0 || h < 0 || h > 23 || m < 0 ||
        m > 59)
        return "";
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", h, m);
    return buf;
}

// Reemplaza (o agrega) un campo de un objeto cJSON
void Poner(cJSON* o, const char* campo, cJSON* valor) {
    if (cJSON_GetObjectItemCaseSensitive(o, campo))
        cJSON_ReplaceItemInObjectCaseSensitive(o, campo, valor);
    else
        cJSON_AddItemToObject(o, campo, valor);
}

bool EnHorario(int desde, int hasta, int64_t mundial_ms) {
    if (desde == hasta)
        return true;  // todo el día
    time_t t = mundial_ms / 1000;
    struct tm tm;
    localtime_r(&t, &tm);
    const int m = tm.tm_hour * 60 + tm.tm_min;
    return desde < hasta ? (m >= desde && m < hasta) : (m >= desde || m < hasta);
}

std::string Bateria(const std::string& b) {
    if (b == "high")
        return "pila bien";
    if (b == "middle")
        return "pila a medias";
    if (b == "low")
        return "⚠️ pila baja";
    return "";
}

}  // namespace

// ----------------------------------------------------------------------------
// Configuración
// ----------------------------------------------------------------------------
SensoresNube::Config SensoresNube::LeerConfig() {
    Config c;
    cJSON* raiz = cJSON_Parse(Madre::GetInstance().GetSeccion("sensores").c_str());
    if (!cJSON_IsObject(raiz)) {
        cJSON_Delete(raiz);
        return c;
    }
    const cJSON* nube = cJSON_GetObjectItemCaseSensitive(raiz, "nube");
    c.id = Texto(nube, "id");
    c.secreto = Texto(nube, "secreto");
    c.region = Texto(nube, "region");
    auto numero = [&](const char* campo, int por_defecto, int minimo, int maximo) {
        const cJSON* v = cJSON_GetObjectItemCaseSensitive(raiz, campo);
        int n = cJSON_IsNumber(v) ? v->valueint : por_defecto;
        return n < minimo ? minimo : (n > maximo ? maximo : n);
    };
    c.cada_s = numero("cada", 90, 30, 3600);
    c.minutos = numero("minutos", 15, 0, 24 * 60);
    int d = Minutos(Texto(raiz, "desde")), h = Minutos(Texto(raiz, "hasta"));
    if (d >= 0 && h >= 0) {
        c.desde_min = d;
        c.hasta_min = h;
    }
    c.sin_radar = Booleano(raiz, "sinRadar", true);
    const cJSON* item;
    cJSON_ArrayForEach (item, cJSON_GetObjectItemCaseSensitive(raiz, "lista")) {
        Sensor s;
        s.dev_id = Texto(item, "devId");
        s.nombre = Texto(item, "nombre");
        s.avisar = Texto(item, "avisar");
        if (s.avisar != "siempre" && s.avisar != "nunca")
            s.avisar = "fuera";
        if (s.nombre.empty())
            s.nombre = "el sensor " + s.dev_id.substr(0, 6);
        // El ID va en la dirección del pedido: sólo letras y números
        bool valido = !s.dev_id.empty() && s.dev_id.size() <= 40;
        for (char ch : s.dev_id)
            valido = valido && isalnum((unsigned char)ch);
        if (valido && c.lista.size() < kMaxSensores)
            c.lista.push_back(std::move(s));
    }
    cJSON_Delete(raiz);
    return c;
}

// ----------------------------------------------------------------------------
// Nube de Tuya (API firmada con HMAC-SHA256)
// ----------------------------------------------------------------------------
bool SensoresNube::PedirUnaVez(const Config& c, const std::string& ruta, const std::string& token,
                               std::string& cuerpo, std::string& error) {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "sin red";
        return false;
    }
    const std::string t = std::to_string(AhoraMundialMs());
    uint8_t azar[16];
    esp_fill_random(azar, sizeof(azar));
    const std::string nonce = Hex(azar, sizeof(azar), false);
    const std::string firma =
        Firmar(c.secreto, c.id + token + t + nonce + "GET\n" + kSha256Vacio + "\n\n" + ruta);
    if (firma.empty()) {
        error = "no se pudo firmar el pedido";
        return false;
    }
    auto http = network->CreateHttp(5);
    if (!http) {
        error = "sin red";
        return false;
    }
    http->SetTimeout(10000);
    http->SetHeader("client_id", c.id);
    http->SetHeader("sign", firma);
    http->SetHeader("sign_method", "HMAC-SHA256");
    http->SetHeader("t", t);
    http->SetHeader("nonce", nonce);
    if (!token.empty())
        http->SetHeader("access_token", token);
    llamadas_++;
    if (auto abierto = http->Open("GET", "https://" + Host(c.region) + ruta); !abierto) {
        error = "no se pudo conectar con la nube de Tuya";
        return false;
    }
    auto estado = http->GetStatusCode();
    const int codigo = estado ? *estado : 0;
    if (codigo == 200)
        cuerpo = http->ReadAll();
    http->Close();
    if (codigo != 200) {
        error = "la nube de Tuya respondió " + std::to_string(codigo);
        return false;
    }
    return true;
}

bool SensoresNube::SacarToken(const Config& c, std::string& error) {
    std::string cuerpo;
    token_.clear();
    if (!PedirUnaVez(c, "/v1.0/token?grant_type=1", "", cuerpo, error))
        return false;
    cJSON* raiz = cJSON_Parse(cuerpo.c_str());
    const cJSON* r = cJSON_GetObjectItemCaseSensitive(raiz, "result");
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(raiz, "success")) && r) {
        token_ = Texto(r, "access_token");
        const cJSON* vence = cJSON_GetObjectItemCaseSensitive(r, "expire_time");
        const int64_t s = cJSON_IsNumber(vence) ? (int64_t)vence->valuedouble : 3600;
        token_vence_ms_ = AhoraMs() + (s > 300 ? s - 120 : s) * 1000;
        token_de_ = c.id + "@" + c.region;
    } else {
        const std::string msg = Texto(raiz, "msg");
        error = "la nube de Tuya no aceptó el Access ID / Secret" +
                (msg.empty() ? std::string() : " (" + msg + ")");
    }
    cJSON_Delete(raiz);
    return !token_.empty();
}

cJSON* SensoresNube::Pedir(const Config& c, const std::string& ruta, std::string& error) {
    for (int intento = 0; intento < 2; intento++) {
        if (token_.empty() || AhoraMs() > token_vence_ms_ || token_de_ != c.id + "@" + c.region) {
            if (!SacarToken(c, error))
                return nullptr;
        }
        std::string cuerpo;
        if (!PedirUnaVez(c, ruta, token_, cuerpo, error))
            return nullptr;
        cJSON* raiz = cJSON_Parse(cuerpo.c_str());
        if (raiz == nullptr) {
            error = "respuesta rara de la nube de Tuya";
            return nullptr;
        }
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(raiz, "success"))) {
            cJSON* r = cJSON_DetachItemFromObjectCaseSensitive(raiz, "result");
            cJSON_Delete(raiz);
            if (r == nullptr)
                error = "respuesta sin datos";
            return r;
        }
        const cJSON* code = cJSON_GetObjectItemCaseSensitive(raiz, "code");
        const int n = cJSON_IsNumber(code) ? code->valueint : 0;
        const std::string msg = Texto(raiz, "msg");
        cJSON_Delete(raiz);
        if ((n == 1010 || n == 1011 || n == 1012) && intento == 0) {
            token_.clear();  // token vencido o inválido: sacar otro
            continue;
        }
        error = "la nube de Tuya dijo: " + (msg.empty() ? std::to_string(n) : msg);
        if (n == 28841002 || n == 28841004)
            error += " (hay que renovar el plan gratis en iot.tuya.com)";
        return nullptr;
    }
    return nullptr;
}

// ----------------------------------------------------------------------------
// Tarea
// ----------------------------------------------------------------------------
void SensoresNube::Start() {
    if (iniciado_)
        return;
    iniciado_ = true;
    arranque_ms_ = AhoraMs();
    RegistrarTelegram();
    xTaskCreate(&SensoresNube::TareaEntrada, "sensores", kTareaPila, this, 2, nullptr);
}

void SensoresNube::ConfigCambio() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        despertar_ = true;
    }
    cv_.notify_one();
}

void SensoresNube::TareaEntrada(void* arg) {
    static_cast<SensoresNube*>(arg)->Tarea();
    vTaskDelete(nullptr);
}

void SensoresNube::Tarea() {
    int64_t proxima = AhoraMs() + 40 * 1000;  // al rato de arrancar (WiFi y reloj en hora)
    while (true) {
        std::function<void()> trabajo;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const int64_t falta = proxima - AhoraMs();
            if (trabajos_.empty() && !despertar_ && falta > 0)
                cv_.wait_for(lock, std::chrono::milliseconds(falta));
            if (!trabajos_.empty()) {
                trabajo = std::move(trabajos_.front());
                trabajos_.pop_front();
            } else if (despertar_) {
                despertar_ = false;
                proxima = AhoraMs();
            }
        }
        if (trabajo) {
            trabajo();
            continue;
        }
        if (AhoraMs() < proxima)
            continue;
        Config c = LeerConfig();
        proxima = AhoraMs() + (int64_t)c.cada_s * 1000;
        if (c.lista.empty() || c.id.empty() || c.secreto.empty())
            continue;
        if (Madre::GetInstance().DireccionPagina().empty() || !RelojEnHora())
            continue;  // sin WiFi o sin hora: no contar como falla
        ConsultarTodos(c);
    }
}

bool SensoresNube::EnTarea(std::function<void()> f, int ms) {
    struct Hecho {
        std::mutex m;
        std::condition_variable cv;
        bool listo = false;
    };
    auto hecho = std::make_shared<Hecho>();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (trabajos_.size() >= 3)
            return false;
        trabajos_.push_back([f = std::move(f), hecho]() {
            f();
            {
                std::lock_guard<std::mutex> l(hecho->m);
                hecho->listo = true;
            }
            hecho->cv.notify_all();
        });
    }
    cv_.notify_one();
    std::unique_lock<std::mutex> lock(hecho->m);
    return hecho->cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return hecho->listo; });
}

void SensoresNube::ConsultarTodos(const Config& c) {
    bool ok = true;
    std::string error;
    for (const auto& s : c.lista) {
        std::string e;
        if (!ConsultarSensor(c, s, e)) {
            ok = false;
            error = e;
        }
    }
    Resultado(ok, error);
}

void SensoresNube::Resultado(bool ok, const std::string& error) {
    std::string aviso;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ok) {
            if (avisado_falla_)
                aviso = "✅ Volví a leer los sensores de movimiento de la nube de Tuya.";
            fallas_seguidas_ = 0;
            avisado_falla_ = false;
            error_nube_.clear();
        } else {
            error_nube_ = error;
            // Unos 10 minutos seguidos sin poder leerlos (o enseguida si son las credenciales)
            const bool credenciales = error.find("Access") != std::string::npos ||
                                      error.find("renovar") != std::string::npos;
            if (++fallas_seguidas_ >= (credenciales ? 1 : 6) && !avisado_falla_) {
                avisado_falla_ = true;
                aviso = "⚠️ No puedo leer los sensores de movimiento: " + error + ".";
            }
        }
    }
    if (!aviso.empty() && Madre::GetInstance().Avisa("equipos_falla"))
        TelegramBot::GetInstance().QueueMessage(aviso);
}

bool SensoresNube::ConsultarSensor(const Config& c, const Sensor& s, std::string& error) {
    const int64_t ahora = AhoraMundialMs();
    int64_t desde;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Estado& st = estados_[s.dev_id];
        // Los datos pueden llegar a la nube con unos segundos de atraso: se mira hacia atrás y se
        // descarta lo ya visto. Nunca más de 15 minutos (al arrancar no avisa cosas viejas).
        desde = ahora - 15 * 60 * 1000;
        if (st.visto_hasta == 0)
            st.visto_hasta = ahora - (int64_t)c.cada_s * 2000;
        if (st.visto_hasta + 1 > desde)
            desde = st.visto_hasta + 1;
    }
    // Los parámetros van en orden alfabético (así se firman)
    char ruta[200];
    snprintf(ruta, sizeof(ruta),
             "/v2.0/cloud/thing/%s/report-logs?codes=pir,battery_state&end_time=%lld&size=20"
             "&start_time=%lld",
             s.dev_id.c_str(), (long long)(ahora + 60000), (long long)desde);
    cJSON* r = Pedir(c, ruta, error);
    if (r == nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        estados_[s.dev_id].error = error;
        return false;
    }
    // Vienen del más nuevo al más viejo: se recorren al revés
    std::vector<int64_t> movimientos;
    std::string bateria;
    int64_t visto = 0;
    const cJSON* logs = cJSON_GetObjectItemCaseSensitive(r, "logs");
    const int n = cJSON_GetArraySize(logs);
    for (int i = n - 1; i >= 0; i--) {
        const cJSON* x = cJSON_GetArrayItem(logs, i);
        const cJSON* et = cJSON_GetObjectItemCaseSensitive(x, "event_time");
        if (!cJSON_IsNumber(et))
            continue;
        const int64_t cuando = (int64_t)et->valuedouble;
        if (cuando < desde)
            continue;
        if (cuando > visto)
            visto = cuando;
        const std::string code = Texto(x, "code");
        const std::string value = Texto(x, "value");
        if (code == "pir" && value == "pir")
            movimientos.push_back(cuando);
        else if (code == "battery_state")
            bateria = value;
    }
    cJSON_Delete(r);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Estado& st = estados_[s.dev_id];
        st.error.clear();
        if (visto > st.visto_hasta)
            st.visto_hasta = visto;
        if (!bateria.empty())
            st.bateria = bateria;
    }
    for (int64_t m : movimientos)
        Movimiento(c, s, m);
    return true;
}

void SensoresNube::Movimiento(const Config& c, const Sensor& s, int64_t cuando) {
    auto& madre = Madre::GetInstance();
    const int64_t atraso = AhoraMundialMs() - cuando;
    const int radar = madre.EstadoRadar();  // 0 sin datos, 1 nadie, 2 movimiento, 3 quieta
    if (atraso < 15 * 60 * 1000)
        madre.MovimientoEnCasa();  // señal de vida para el bienestar

    bool avisar = s.avisar != "nunca" && EnHorario(c.desde_min, c.hasta_min, cuando) &&
                  atraso < 15 * 60 * 1000 && madre.Avisa("sensores");  // Ajustes > Avisos
    const bool en_pausa = AhoraMundialMs() < pausa_hasta_ms_.load();  // pausa desde Telegram
    if (avisar && s.avisar == "fuera")
        avisar = radar == 1 || (radar == 0 && c.sin_radar);

    int callados = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Estado& st = estados_[s.dev_id];
        st.ultimo_mov = cuando;
        st.recientes.push_back(cuando);
        if (st.recientes.size() > kRecientes)
            st.recientes.erase(st.recientes.begin());
        if (avisar && en_pausa) {
            st.callados++;  // en pausa: se cuenta para el próximo aviso
            avisar = false;
        }
        if (avisar && st.ultimo_aviso_ms != 0 &&
            AhoraMs() - st.ultimo_aviso_ms < (int64_t)c.minutos * 60 * 1000) {
            st.callados++;  // ya avisé hace poco: no repetir
            avisar = false;
        }
        if (avisar) {
            st.ultimo_aviso_ms = AhoraMs();
            callados = st.callados;
            st.callados = 0;
        }
    }
    ESP_LOGI(TAG, "Movimiento en %s a las %s (radar %d)%s", s.nombre.c_str(),
             HoraDe(cuando).c_str(), radar, avisar ? ": aviso" : "");
    if (!avisar)
        return;

    std::string pieza;
    if (radar == 1)
        pieza = "Mamá no está en la pieza (el radar no ve a nadie).";
    else if (radar == 0)
        pieza = "No sé si mamá está en la pieza (el radar no tiene datos).";
    else
        pieza = "El radar ve a alguien en la pieza: ¿hay alguien más en la casa?";
    std::string texto = "🚶 Movimiento en " + s.nombre + " a las " + HoraDe(cuando) + ". " + pieza;
    if (callados > 0)
        texto += "\n(Además hubo " + std::to_string(callados) +
                 (callados == 1 ? " movimiento" : " movimientos") + " desde el aviso anterior.)";
    // Con botones para pausar los avisos (por eso va por la cola urgente, que acepta botones)
    TelegramBot::GetInstance().QueueUrgent(texto, "", BotonesAviso(c));
    madre.AnotarEvento("🚶 " + HoraDe(cuando) + " movimiento en " + s.nombre +
                       (radar == 1 ? " (no estaba en la pieza)" : ""));
}

// ----------------------------------------------------------------------------
// Telegram: /sensores
// ----------------------------------------------------------------------------
std::string SensoresNube::TextoTelegram() {
    Config c = LeerConfig();
    if (c.lista.empty())
        return "No hay sensores de movimiento cargados. Se agregan en la pestaña Equipos de la "
               "página: " +
               Madre::GetInstance().DireccionPagina();
    std::string t = "🚶 Sensores de movimiento\n\n";
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& s : c.lista) {
        const Estado& st = estados_[s.dev_id];
        t += "• " + s.nombre + ": ";
        if (st.ultimo_mov == 0) {
            t += "sin movimientos desde que prendí";
        } else {
            t += "último movimiento " + HoraDe(st.ultimo_mov) + " (" + HaceMundial(st.ultimo_mov) +
                 ")";
            if (st.recientes.size() > 1) {
                t += "\n   Antes:";
                for (size_t i = st.recientes.size() - 1; i-- > 0;)
                    t += " " + HoraDe(st.recientes[i]);
            }
        }
        if (!st.bateria.empty())
            t += "\n   " + Bateria(st.bateria);
        if (!st.error.empty())
            t += "\n   (" + st.error + ")";
        t += "\n";
    }
    const int radar = Madre::GetInstance().EstadoRadar();
    t += std::string("\nRadar de la pieza: ") +
         (radar == 0 ? "sin datos" : radar == 1 ? "no hay nadie" : "la ve") + "\n";
    char horario[64];
    if (c.desde_min == c.hasta_min)
        snprintf(horario, sizeof(horario), "todo el día");
    else
        snprintf(horario, sizeof(horario), "de %02d:%02d a %02d:%02d", c.desde_min / 60,
                 c.desde_min % 60, c.hasta_min / 60, c.hasta_min % 60);
    t += std::string("Avisos: ") + horario + ", cada " + std::to_string(c.cada_s) +
         " s le pregunto a la nube.";
    const int64_t horas = (AhoraMs() - arranque_ms_) / 3600000;
    t += "\nPedidos a la nube: " + std::to_string(llamadas_.load()) +" en " +
         std::to_string(horas) + " h.";
    return t;
}

void SensoresNube::RegistrarTelegram() {
    TelegramBot::GetInstance().AddAdminCommand(
        [this](const std::string& cmd, const std::string& arg, std::string& texto,
               std::string& botones) {
            if (cmd != "/sensores")
                return false;
            // "/sensores horario 22:00 08:00", "/sensores horario todo", "/sensores minutos 30"
            if (!arg.empty()) {
                char que[16] = {0}, a[8] = {0}, b[8] = {0};
                int n = sscanf(arg.c_str(), "%15s %7s %7s", que, a, b);
                bool ok = false;
                if (n >= 2 && strcmp(que, "horario") == 0 && strcmp(a, "todo") == 0) {
                    ok = CambiarConfig([](cJSON* r) {
                        Poner(r, "desde", cJSON_CreateString("00:00"));
                        Poner(r, "hasta", cJSON_CreateString("00:00"));
                    });
                } else if (n == 3 && strcmp(que, "horario") == 0) {
                    std::string d = HoraTexto(a), h = HoraTexto(b);
                    ok = !d.empty() && !h.empty() && CambiarConfig([&](cJSON* r) {
                        Poner(r, "desde", cJSON_CreateString(d.c_str()));
                        Poner(r, "hasta", cJSON_CreateString(h.c_str()));
                    });
                } else if (n == 2 && strcmp(que, "minutos") == 0) {
                    char* fin = nullptr;
                    long m = strtol(a, &fin, 10);
                    ok = fin && *fin == 0 && m >= 0 && m <= 24 * 60 &&
                         CambiarConfig([m](cJSON* r) { Poner(r, "minutos", cJSON_CreateNumber(m)); });
                }
                texto = ok ? "✅ Listo, cambiado.\n\n"
                           : "No lo entendí. Ejemplos:\n/sensores horario 22:00 08:00\n"
                             "/sensores horario todo\n/sensores minutos 30\n\n";
                texto += MenuTelegram(botones);
                return true;
            }
            texto = MenuTelegram(botones);
            return true;
        },
        "/sensores - movimientos de los sensores y cuándo avisar (pausar, horario, minutos)");

    TelegramBot::GetInstance().AddCallbackHandler(
        [this](const std::string& data, std::string& texto, std::string& botones) {
            if (data.rfind("sen:", 0) != 0)
                return false;
            const std::string id = data.substr(4);
            const Config c = LeerConfig();
            const int64_t ahora = AhoraMundialMs();
            bool ok = true;
            std::string hecho;
            if (id == "p60" || id == "p180") {
                const int min = id == "p60" ? 60 : 180;
                pausa_hasta_ms_ = ahora + (int64_t)min * 60 * 1000;
                hecho = "🔕 Avisos de movimiento en pausa hasta las " + HoraDe(pausa_hasta_ms_) + ".";
            } else if (id == "pfin") {
                pausa_hasta_ms_ = FinDelHorario(c);
                hecho = "🔕 Avisos de movimiento en pausa hasta las " + HoraDe(pausa_hasta_ms_) + ".";
            } else if (id == "p0") {
                pausa_hasta_ms_ = 0;
                hecho = "🔔 Se terminó la pausa: vuelvo a avisar los movimientos.";
            } else if (id == "tog") {
                const bool antes = Madre::GetInstance().Avisa("sensores");
                ok = Madre::GetInstance().CambiarAjuste("avisos", "sensores", cJSON_CreateBool(!antes));
                hecho = antes ? "⛔ Avisos de movimiento apagados." : "🔔 Avisos de movimiento prendidos.";
            } else if (id == "m+" || id == "m-") {
                static const int kPasos[] = {0, 5, 15, 30, 60, 120, 240};
                const int n = sizeof(kPasos) / sizeof(kPasos[0]);
                int i = 0;
                while (i < n - 1 && kPasos[i] < c.minutos)
                    i++;  // primer paso >= actual
                if (id == "m+")
                    i = kPasos[i] > c.minutos ? i : std::min(i + 1, n - 1);
                else
                    i = std::max(i - 1, 0);
                const int m = kPasos[i];
                ok = CambiarConfig([m](cJSON* r) { Poner(r, "minutos", cJSON_CreateNumber(m)); });
                hecho = "⏱ Mínimo entre avisos del mismo sensor: " + std::to_string(m) + " min.";
            } else if (id == "hnoche" || id == "htodo") {
                const char* d = id == "hnoche" ? "22:00" : "00:00";
                const char* h = id == "hnoche" ? "08:00" : "00:00";
                ok = CambiarConfig([&](cJSON* r) {
                    Poner(r, "desde", cJSON_CreateString(d));
                    Poner(r, "hasta", cJSON_CreateString(h));
                });
                hecho = id == "hnoche" ? "🌙 Aviso sólo de 22:00 a 08:00." : "☀️ Aviso a toda hora.";
            } else if (id != "menu") {
                return false;
            }
            texto = ok ? (hecho.empty() ? "" : hecho + "\n\n") : "No lo pude cambiar.\n\n";
            texto += MenuTelegram(botones);
            return true;
        });
}

std::string SensoresNube::BotonesAviso(const Config& c) {
    return "{\"inline_keyboard\":[[{\"text\":\"🔕 1 hora\",\"callback_data\":\"sen:p60\"},"
           "{\"text\":\"🔕 3 horas\",\"callback_data\":\"sen:p180\"},"
           "{\"text\":\"🔕 Hasta las " +
           HoraDe(FinDelHorario(c)) +
           "\",\"callback_data\":\"sen:pfin\"}],"
           "[{\"text\":\"⚙️ Cuándo avisar\",\"callback_data\":\"sen:menu\"}]]}";
}

int64_t SensoresNube::FinDelHorario(const Config& c) {
    const int fin = c.desde_min == c.hasta_min ? 8 * 60 : c.hasta_min;
    time_t ahora = time(nullptr);
    struct tm tm;
    localtime_r(&ahora, &tm);
    tm.tm_hour = fin / 60;
    tm.tm_min = fin % 60;
    tm.tm_sec = 0;
    time_t t = mktime(&tm);
    if (t <= ahora) {
        tm.tm_mday++;
        tm.tm_isdst = -1;
        t = mktime(&tm);
    }
    return (int64_t)t * 1000;
}

bool SensoresNube::CambiarConfig(const std::function<void(cJSON*)>& cambio) {
    auto& madre = Madre::GetInstance();
    cJSON* raiz = cJSON_Parse(madre.GetSeccion("sensores").c_str());
    if (!cJSON_IsObject(raiz)) {
        cJSON_Delete(raiz);
        raiz = cJSON_CreateObject();
    }
    cambio(raiz);
    char* txt = cJSON_PrintUnformatted(raiz);
    cJSON_Delete(raiz);
    if (!txt)
        return false;
    const std::string json = txt;
    cJSON_free(txt);
    return madre.GuardarSeccion("sensores", json) == 200;
}

std::string SensoresNube::MenuTelegram(std::string& botones) {
    const Config c = LeerConfig();
    std::string t = TextoTelegram();
    if (c.lista.empty()) {
        botones.clear();
        return t;
    }
    const bool prendidos = Madre::GetInstance().Avisa("sensores");
    const int64_t pausa = pausa_hasta_ms_.load();
    const bool en_pausa = pausa > AhoraMundialMs();
    t += "\n\n🔔 Avisos por Telegram: ";
    if (!prendidos)
        t += "apagados.";
    else if (en_pausa)
        t += "en pausa hasta las " + HoraDe(pausa) + ".";
    else
        t += "prendidos.";
    t += "\n⏱ Mínimo entre avisos del mismo sensor: " + std::to_string(c.minutos) + " min.";
    t += "\nTambién podés escribir: /sensores horario 23:00 07:00 · /sensores minutos 30";

    botones = "{\"inline_keyboard\":[";
    botones += std::string("[{\"text\":\"") +
               (prendidos ? "✅ Avisos de movimiento" : "⬜ Avisos de movimiento") +
               "\",\"callback_data\":\"sen:tog\"}],";
    if (en_pausa)
        botones += "[{\"text\":\"▶️ Quitar la pausa\",\"callback_data\":\"sen:p0\"}],";
    botones += "[{\"text\":\"🔕 1 hora\",\"callback_data\":\"sen:p60\"},"
               "{\"text\":\"🔕 3 horas\",\"callback_data\":\"sen:p180\"},"
               "{\"text\":\"🔕 Hasta las " +
               HoraDe(FinDelHorario(c)) +
               "\",\"callback_data\":\"sen:pfin\"}],"
               "[{\"text\":\"🌙 Sólo de noche (22 a 8)\",\"callback_data\":\"sen:hnoche\"},"
               "{\"text\":\"☀️ A toda hora\",\"callback_data\":\"sen:htodo\"}],"
               "[{\"text\":\"⏱ Minutos -\",\"callback_data\":\"sen:m-\"},"
               "{\"text\":\"⏱ Minutos +\",\"callback_data\":\"sen:m+\"}]]}";
    return t;
}

// ----------------------------------------------------------------------------
// Página web
// ----------------------------------------------------------------------------
void SensoresNube::RegistrarPaginas(httpd_handle_t servidor) {
    httpd_uri_t estado = {};
    estado.uri = "/api/sensores-estado";
    estado.method = HTTP_GET;
    estado.handler = &SensoresNube::EstadoHandler;
    httpd_register_uri_handler(servidor, &estado);

    httpd_uri_t buscar = {};
    buscar.uri = "/api/sensores-buscar";
    buscar.method = HTTP_GET;
    buscar.handler = &SensoresNube::BuscarHandler;
    httpd_register_uri_handler(servidor, &buscar);
}

int SensoresNube::EstadoHandler(httpd_req_t* req) {
    auto& m = GetInstance();
    cJSON* raiz = cJSON_CreateObject();
    cJSON* lista = cJSON_AddObjectToObject(raiz, "sensores");
    {
        std::lock_guard<std::mutex> lock(m.mutex_);
        cJSON_AddStringToObject(raiz, "error", m.error_nube_.c_str());
        cJSON_AddNumberToObject(raiz, "llamadas", m.llamadas_.load());
        cJSON_AddNumberToObject(raiz, "horas", (double)((AhoraMs() - m.arranque_ms_) / 3600000));
        for (const auto& [id, st] : m.estados_) {
            cJSON* o = cJSON_AddObjectToObject(lista, id.c_str());
            cJSON_AddStringToObject(o, "ultimo",
                                    st.ultimo_mov ? (HoraDe(st.ultimo_mov) + " (" +
                                                     HaceMundial(st.ultimo_mov) + ")")
                                                        .c_str()
                                                  : "");
            cJSON_AddStringToObject(o, "bateria", Bateria(st.bateria).c_str());
            cJSON_AddStringToObject(o, "error", st.error.c_str());
        }
    }
    cJSON_AddNumberToObject(raiz, "radar", Madre::GetInstance().EstadoRadar());
    return ResponderJson(req, raiz);
}

// Lista los sensores de movimiento del proyecto de la nube (con las credenciales guardadas)
int SensoresNube::BuscarHandler(httpd_req_t* req) {
    auto& m = GetInstance();
    struct Salida {
        std::string error;
        cJSON* lista = nullptr;
        ~Salida() { cJSON_Delete(lista); }  // por si la nube contestó tarde
    };
    auto salida = std::make_shared<Salida>();
    const bool a_tiempo = m.EnTarea(
        [&m, salida]() {
            Config c = m.LeerConfig();
            if (c.id.empty() || c.secreto.empty()) {
                salida->error = "primero guardá el Access ID y el Access Secret";
                return;
            }
            if (!RelojEnHora()) {
                salida->error = "el XiaoZhi todavía no tiene la hora";
                return;
            }
            std::string error;
            cJSON* r = m.Pedir(c, "/v2.0/cloud/thing/device?page_size=20", error);
            if (r == nullptr) {
                salida->error = error;
                return;
            }
            cJSON* lista = cJSON_CreateArray();
            const cJSON* x;
            cJSON_ArrayForEach (x, r) {
                const std::string cat = Texto(x, "category");
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "devId", Texto(x, "id").c_str());
                cJSON_AddStringToObject(o, "nombre", Texto(x, "name").c_str());
                cJSON_AddStringToObject(o, "categoria", cat.c_str());
                cJSON_AddBoolToObject(o, "movimiento", cat == "pir");
                cJSON_AddItemToArray(lista, o);
            }
            cJSON_Delete(r);
            salida->lista = lista;
        },
        25000);
    cJSON* resp = cJSON_CreateObject();
    if (!a_tiempo) {
        cJSON_AddStringToObject(resp, "error", "la nube de Tuya no contestó a tiempo");
    } else if (salida->lista) {
        cJSON_AddItemToObject(resp, "equipos", salida->lista);
        salida->lista = nullptr;
    } else {
        cJSON_AddStringToObject(resp, "error", salida->error.c_str());
    }
    return ResponderJson(req, resp);
}
