// Sensores de movimiento a pila (Tuya / Smart Life) leídos desde la nube de Tuya.
//
// Los sensores a pila duermen casi todo el tiempo: se despiertan cuando detectan movimiento, se lo
// mandan a la nube de Tuya y se vuelven a dormir. Por eso no se les puede preguntar por la red
// local como a las térmicas: XC le pregunta a la nube (API de iot.tuya.com, con el Access ID y el
// Access Secret del proyecto) cada tanto qué movimientos informaron.
//
// - Se configuran en la pestaña "Equipos" de la página (sección "sensores" de Madre).
// - Con cada movimiento: cuenta como señal de vida de mamá (bienestar) y, si corresponde según el
//   radar de la pieza y el horario, avisa por Telegram.
// - Telegram: /sensores muestra los últimos movimientos y botones para elegir cuándo avisar
//   (prender/apagar, pausar un rato, horario, minutos entre avisos). Cada aviso de movimiento
//   trae botones para pausarlos. La pausa se guarda sólo en memoria (si se reinicia, se pierde).
// - Una tarea propia hace los pedidos HTTPS (nunca la tarea principal).
//
// Sección "sensores" (JSON):
// {"nube":{"id","secreto","region"}, "cada":90, "desde":"22:00", "hasta":"08:00", "minutos":15,
//  "sinRadar":true, "lista":[{"devId","nombre","avisar":"fuera|siempre|nunca"}]}
//
// Sólo se compila con CONFIG_MADRE_EQUIPOS.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct cJSON;
typedef struct httpd_req httpd_req_t;
typedef void* httpd_handle_t;

class SensoresNube {
public:
    static SensoresNube& GetInstance() {
        static SensoresNube instancia;
        return instancia;
    }

    // Llamar una vez (desde Madre::Start).
    void Start();
    // Agrega /api/sensores-estado y /api/sensores-buscar. Usa 2 lugares.
    void RegistrarPaginas(httpd_handle_t servidor);
    // Se guardó la sección "sensores" desde la página: consultar ya con los datos nuevos.
    void ConfigCambio();

private:
    SensoresNube() = default;

    struct Sensor {
        std::string dev_id;
        std::string nombre;
        std::string avisar = "fuera";  // "fuera" (si no está en la pieza), "siempre", "nunca"
    };
    struct Config {
        std::string id, secreto, region;
        int cada_s = 90;
        int desde_min = 22 * 60, hasta_min = 8 * 60;  // horario de avisos (iguales = todo el día)
        int minutos = 15;                              // mínimo entre avisos del mismo sensor
        bool sin_radar = true;                         // avisar aunque el radar no tenga datos
        std::vector<Sensor> lista;
    };
    Config LeerConfig();

    // ---- Nube (sólo desde la tarea)
    std::string token_;
    int64_t token_vence_ms_ = 0;
    std::string token_de_;  // id+región con que se sacó el token
    // GET firmado. Devuelve "result" (lo libera quien llama) o nullptr y el error.
    cJSON* Pedir(const Config& c, const std::string& ruta, std::string& error);
    bool PedirUnaVez(const Config& c, const std::string& ruta, const std::string& token,
                     std::string& cuerpo, std::string& error);
    bool SacarToken(const Config& c, std::string& error);

    // ---- Estado (protegido por mutex_)
    struct Estado {
        int64_t visto_hasta = 0;  // event_time (ms, hora mundial) del último dato leído
        int64_t ultimo_mov = 0;   // event_time del último movimiento
        std::vector<int64_t> recientes;  // últimos movimientos (más nuevo al final)
        std::string bateria;      // "high", "middle", "low"
        int64_t ultimo_aviso_ms = 0;
        int callados = 0;         // movimientos sin aviso desde el último aviso
        std::string error;
    };
    std::map<std::string, Estado> estados_;
    std::mutex mutex_;
    std::string error_nube_;      // último error general (credenciales, plan vencido...)
    int fallas_seguidas_ = 0;
    bool avisado_falla_ = false;
    std::atomic<int> llamadas_{0};  // pedidos a la nube desde que arrancó
    int64_t arranque_ms_ = 0;

    // ---- Tarea
    std::deque<std::function<void()>> trabajos_;
    std::condition_variable cv_;
    bool iniciado_ = false;
    bool despertar_ = false;      // cambió la configuración: consultar ya
    static void TareaEntrada(void* arg);
    void Tarea();
    void ConsultarTodos(const Config& c);
    bool ConsultarSensor(const Config& c, const Sensor& s, std::string& error);
    void Movimiento(const Config& c, const Sensor& s, int64_t cuando);
    // Corre f en la tarea y espera hasta ms. false si no terminó a tiempo.
    bool EnTarea(std::function<void()> f, int ms);
    void Resultado(bool ok, const std::string& error);

    std::string TextoTelegram();
    // /sensores: texto + botones para elegir cuándo llegan los avisos
    std::string MenuTelegram(std::string& botones);
    // Botones que van con cada aviso de movimiento (pausar)
    std::string BotonesAviso(const Config& c);
    // Cambia la sección "sensores" (como la página) y la guarda. false si no se pudo.
    bool CambiarConfig(const std::function<void(cJSON*)>& cambio);
    // Próxima vez que termina el horario de avisos (o las 8:00 si avisa todo el día)
    int64_t FinDelHorario(const Config& c);
    std::atomic<int64_t> pausa_hasta_ms_{0};  // hora mundial (ms); 0 = sin pausa
    void RegistrarTelegram();
    static int EstadoHandler(httpd_req_t* req);
    static int BuscarHandler(httpd_req_t* req);
};
