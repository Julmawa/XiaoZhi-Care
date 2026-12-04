// Equipos de la casa (térmicas y enchufes Tuya / Smart Life) que XC maneja por la red local.
//
// - Se registran en la pestaña "Equipos" de la página (sección "equipos" de Madre).
// - Por voz: la IA tiene que preguntarle antes a la usuaria ("¿Querés que prenda el aire?").
// - Por Telegram: /equipos con botones Prender / Apagar.
// - Una tarea propia habla con los equipos (nunca la tarea principal) y los consulta cada minuto
//   para avisar por Telegram si alguno cambió solo (por ejemplo, si saltó la térmica).
// - Aires por infrarrojo (aires_ir.cc): un Broadlink hace de control remoto con botones
//   aprendidos (apagar, encender, temperaturas). Si el aire tiene una térmica asociada y está
//   cortada, primero le da corriente.
//
// Sólo se compila con CONFIG_MADRE_EQUIPOS.

#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "broadlink_local.h"
#include "tuya_local.h"

typedef struct httpd_req httpd_req_t;
typedef void* httpd_handle_t;

class Equipos {
public:
    static Equipos& GetInstance() {
        static Equipos instancia;
        return instancia;
    }

    // Llamar una vez (desde Madre::Start).
    void Start();
    // Agrega las direcciones de la página (/api/equipos-* y /api/ir-*). Usa 8 lugares.
    void RegistrarPaginas(httpd_handle_t servidor);

private:
    Equipos() = default;

    struct Registro {
        tuya::Equipo e;
        std::string nombre;
        std::string apodos;     // otras formas de nombrarlo, separadas por comas
        bool voz = true;        // la usuaria lo puede manejar por voz
        bool confirmar = true;  // por voz, preguntarle antes de hacerlo
        bool avisar = true;     // avisar por Telegram los cambios
    };
    std::vector<Registro> Leer();
    static bool Convertir(const struct cJSON* item, Registro& r);
    // Elige entre varios nombres ("nombre apodos") el que dijo la usuaria. -1 si ninguno o empate.
    struct Candidato {
        std::string nombres;
        bool voz = true;
    };
    static int Elegir(const std::vector<Candidato>& lista, const std::string& dicho, bool solo_voz);

    struct Estado {
        bool conocido = false;
        bool encendido = false;
        int fallas = 0;
        bool avisado_falla = false;
        int64_t primera_falla_ms = 0;  // cuándo empezó la racha de fallas
        int64_t ultimo_ok_ms = 0;
        int64_t orden_ms = 0;  // última orden mandada desde XC (para no avisar ese cambio)
        std::string dps;
        std::string error;
    };
    std::map<std::string, Estado> estados_;  // por ID, protegido por mutex_

    struct Espera {
        std::mutex m;
        std::condition_variable cv;
        bool listo = false;
        tuya::Resultado r;
        std::string version;  // para "detectar"
    };
    enum Accion { kConsultar = -1, kApagar = 0, kPrender = 1, kDetectar = 2 };
    struct Orden {
        Registro reg;
        int accion;
        std::string origen;  // "voz", "telegram", "página", "" (consulta periódica)
        std::shared_ptr<Espera> espera;
        std::function<tuya::Resultado()> trabajo;  // si está, se hace esto (aires por IR)
    };
    std::deque<Orden> cola_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool iniciado_ = false;

    std::shared_ptr<Espera> Encolar(const Registro& reg, int accion, const std::string& origen);
    std::shared_ptr<Espera> EncolarTrabajo(std::function<tuya::Resultado()> trabajo);
    static bool EsperarResultado(const std::shared_ptr<Espera>& espera, int ms, tuya::Resultado& r);
    static void TareaEntrada(void* arg);
    void Tarea();
    void Ejecutar(Orden& orden);
    void ConsultarTodos();
    void Actualizar(const Registro& reg, const tuya::Resultado& r, bool por_orden,
                    const std::string& origen);

    // Voz: confirmación pendiente ("tuya:<id>:1", "ir:<aire>:<botón>")
    std::string pendiente_;
    int64_t pendiente_ms_ = 0;
    // Devuelve true si la orden ya fue preguntada y ahora viene confirmada; si no, la deja
    // pendiente.
    bool Confirmada(const std::string& clave, bool confirmado);

    // ---- Aires por infrarrojo (aires_ir.cc). Sección "controles" de Madre:
    // {"remotos":[{nombre, ip, mac, tipo}], "aires":[{id, nombre, apodos, remoto (MAC), termica
    //  (ID Tuya), voz, confirmar, avisar, botones:[{id, que: apagar|encender|temp, modo, temp}]}]}
    // Los códigos aprendidos se guardan aparte, uno por botón (espacio de nombres "madreir").
    struct Boton {
        std::string id;
        std::string que;     // "apagar", "encender", "temp" o "otro"
        std::string nombre;  // para "otro": "Subir volumen", "Canal 5"...
        std::string modo;    // "frio", "calor"... (para "temp")
        int temp = 0;
    };
    // Dispositivo con control remoto: aire, tele, ventilador u otro ("tipo")
    struct Aire {
        std::string id, tipo, nombre, apodos, remoto, termica;
        bool voz = true, confirmar = true, avisar = true;
        std::vector<Boton> botones;
    };
    struct Remoto {
        std::string nombre;
        broadlink::Control c;
    };
    struct EstadoAire {
        std::string ultimo;  // "apagado", "prendido en frío 24°"
        int64_t ms = 0;
        std::string error;
    };
    std::map<std::string, EstadoAire> estados_aire_;  // por id de aire, protegido por mutex_
    std::vector<Aire> LeerAires(std::vector<Remoto>* remotos = nullptr);
    static std::string DescribirBoton(const Boton& b);
    static bool LeerCodigo(const std::string& id, std::vector<uint8_t>& codigo);
    static bool GuardarCodigo(const std::string& id, const std::vector<uint8_t>& codigo);
    static void BorrarCodigo(const std::string& id);
    static int EspacioLibre();
    // Manda un botón (en la tarea de equipos). Da corriente con la térmica si hace falta.
    std::shared_ptr<Espera> EncolarBoton(const Aire& aire, const Boton& boton,
                                         const std::string& origen);
    tuya::Resultado HacerBoton(const Aire& aire, const Boton& boton, const std::string& origen);
    std::string CambiarAire(const Aire& aire, bool prender, bool confirmado);
    std::string TemperaturaAire(const std::string& dicho, int temp, const std::string& modo,
                                bool confirmado);
    std::string BotonDispositivo(const std::string& dicho, const std::string& boton,
                                 bool confirmado);
    std::string UsarBoton(const Aire& aire, const Boton& boton, bool confirmado,
                          const std::string& pregunta, const std::string& hecho);
    std::string TextoAires(bool para_voz);
    void BotonesAires(struct cJSON* filas);
    std::string BotonTelegram(const std::string& data);
    static int IrEstadoHandler(httpd_req_t* req);
    static int IrBuscarHandler(httpd_req_t* req);
    static int IrAprenderHandler(httpd_req_t* req);
    static int IrEnviarHandler(httpd_req_t* req);
    static int IrBorrarHandler(httpd_req_t* req);

    std::string TextoEstados(bool para_voz);
    std::string BotonesTelegram();
    std::string Cambiar(const std::string& dicho, bool prender, bool confirmado);
    void RegistrarHerramientas();
    void RegistrarTelegram();

    static int EstadoHandler(httpd_req_t* req);
    static int AccionHandler(httpd_req_t* req);
    static int BuscarHandler(httpd_req_t* req);
};
