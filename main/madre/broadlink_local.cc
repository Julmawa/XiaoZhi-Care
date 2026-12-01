// Protocolo local de Broadlink. Ver broadlink_local.h.
//
// Paquete: cabecera de 0x38 bytes (5aa5aa555aa5aa55, suma de control, tipo de equipo, tipo de
// paquete, contador, MAC al revés, id de sesión, suma de los datos) + datos cifrados con
// AES-128-CBC (IV fijo, relleno con ceros). 0x65 = autenticar, 0x6a = orden.

#include "broadlink_local.h"

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <psa/crypto.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "Broadlink"

namespace broadlink {
namespace {

using Bytes = std::vector<uint8_t>;

const uint8_t kClaveInicial[16] = {0x09, 0x76, 0x28, 0x34, 0x3f, 0xe9, 0x9e, 0x23,
                                   0x76, 0x5c, 0x15, 0x13, 0xac, 0xcf, 0x8b, 0x02};
const uint8_t kIv[16] = {0x56, 0x2e, 0x17, 0x99, 0x6d, 0x09, 0x3d, 0x28,
                         0xdd, 0xb3, 0xba, 0x69, 0x5a, 0x2e, 0x6f, 0x58};
constexpr int kPuerto = 80;

enum : uint32_t { kOrdenEnviar = 2, kOrdenAprender = 3, kOrdenLeerAprendido = 4 };

int64_t AhoraMs() { return esp_timer_get_time() / 1000; }

uint16_t Suma(const uint8_t* d, size_t n) {
    uint32_t s = 0xBEAF;
    for (size_t i = 0; i < n; i++)
        s += d[i];
    return s & 0xFFFF;
}

void Poner16(uint8_t* p, uint16_t v) {
    p[0] = v & 0xFF;
    p[1] = v >> 8;
}

bool LeerMac(const std::string& texto, uint8_t mac[6]) {
    unsigned int b[6];
    if (sscanf(texto.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4],
               &b[5]) != 6)
        return false;
    for (int i = 0; i < 6; i++)
        mac[i] = (uint8_t)b[i];
    return true;
}

// AES-128-CBC sin relleno, con el IV fijo de Broadlink
bool Aes(const uint8_t clave[16], const uint8_t* in, size_t n, uint8_t* out, bool cifrar) {
    if (n % 16 != 0 || psa_crypto_init() != PSA_SUCCESS)
        return false;
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 128);
    psa_set_key_algorithm(&a, PSA_ALG_CBC_NO_PADDING);
    psa_set_key_usage_flags(&a, cifrar ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_key_id_t id = 0;
    psa_status_t s = psa_import_key(&a, clave, 16, &id);
    psa_reset_key_attributes(&a);
    if (s != PSA_SUCCESS)
        return false;
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    s = cifrar ? psa_cipher_encrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING)
               : psa_cipher_decrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING);
    size_t l1 = 0, l2 = 0;
    if (s == PSA_SUCCESS)
        s = psa_cipher_set_iv(&op, kIv, 16);
    if (s == PSA_SUCCESS)
        s = psa_cipher_update(&op, in, n, out, n, &l1);
    if (s == PSA_SUCCESS)
        s = psa_cipher_finish(&op, out + l1, n - l1, &l2);
    psa_cipher_abort(&op);
    psa_destroy_key(id);
    return s == PSA_SUCCESS && l1 + l2 == n;
}

class Udp {
public:
    Udp() {
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ >= 0) {
            int uno = 1;
            setsockopt(sock_, SOL_SOCKET, SO_BROADCAST, &uno, sizeof(uno));
            sockaddr_in dir = {};
            dir.sin_family = AF_INET;
            dir.sin_addr.s_addr = htonl(INADDR_ANY);
            bind(sock_, (sockaddr*)&dir, sizeof(dir));
        }
    }
    ~Udp() {
        if (sock_ >= 0)
            close(sock_);
    }
    bool ok() const { return sock_ >= 0; }
    int puerto() const {
        sockaddr_in dir = {};
        socklen_t l = sizeof(dir);
        getsockname(sock_, (sockaddr*)&dir, &l);
        return ntohs(dir.sin_port);
    }
    bool Mandar(const Bytes& d, uint32_t ip) {
        sockaddr_in dir = {};
        dir.sin_family = AF_INET;
        dir.sin_port = htons(kPuerto);
        dir.sin_addr.s_addr = ip;
        return sendto(sock_, d.data(), d.size(), 0, (sockaddr*)&dir, sizeof(dir)) == (int)d.size();
    }
    // Espera un paquete; devuelve su largo (0 si no llegó nada a tiempo)
    int Recibir(Bytes& d, int ms, uint32_t* de = nullptr) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(sock_, &rd);
        timeval tv = {ms / 1000, (ms % 1000) * 1000};
        if (select(sock_ + 1, &rd, nullptr, nullptr, &tv) <= 0)
            return 0;
        d.resize(1024);
        sockaddr_in dir = {};
        socklen_t l = sizeof(dir);
        int n = recvfrom(sock_, d.data(), d.size(), 0, (sockaddr*)&dir, &l);
        if (n <= 0)
            return 0;
        d.resize(n);
        if (de)
            *de = dir.sin_addr.s_addr;
        return n;
    }

private:
    int sock_ = -1;
};

class Sesion {
public:
    explicit Sesion(const Control& c) : c_(c) {
        memcpy(clave_, kClaveInicial, 16);
        LeerMac(c.mac, mac_);
        inet_pton(AF_INET, c.ip.c_str(), &ip_);
        uint16_t r = esp_random() & 0x7FFF;
        contador_ = r | 0x8000;
    }

    std::string error;

    bool Autenticar() {
        Bytes p(0x50, 0);
        memset(p.data() + 0x04, 0x31, 16);
        p[0x1E] = 0x01;
        p[0x2D] = 0x01;
        memcpy(p.data() + 0x30, "Test 1", 6);
        Bytes r;
        if (!Pedir(0x65, p, r)) {
            if (error.empty())
                error = "no aceptó la conexión (¿está bloqueado en la app Broadlink?)";
            return false;
        }
        if (r.size() < 20) {
            error = "respuesta rara al autenticar";
            return false;
        }
        id_ = r[0] | (r[1] << 8) | (r[2] << 16) | ((uint32_t)r[3] << 24);
        memcpy(clave_, r.data() + 4, 16);
        return true;
    }

    // Orden de control remoto. "datos" = lo que devuelve (sin cabeceras).
    bool Orden(uint32_t orden, const Bytes& datos, Bytes& resp, bool* sin_dato = nullptr) {
        Bytes p;
        const bool rm4 = EsRm4(c_.devtype);
        if (rm4) {
            uint16_t largo = datos.size() + 4;
            p.push_back(largo & 0xFF);
            p.push_back(largo >> 8);
        }
        for (int i = 0; i < 4; i++)
            p.push_back((orden >> (8 * i)) & 0xFF);
        p.insert(p.end(), datos.begin(), datos.end());
        Bytes r;
        if (!Pedir(0x6A, p, r, sin_dato))
            return false;
        if (rm4) {
            if (r.size() < 6)
                return false;
            size_t largo = r[0] | (r[1] << 8);
            size_t fin = std::min(r.size(), largo + 2);
            resp.assign(r.begin() + std::min<size_t>(6, fin), r.begin() + fin);
        } else {
            if (r.size() < 4)
                return false;
            resp.assign(r.begin() + 4, r.end());
        }
        return true;
    }

private:
    const Control& c_;
    uint8_t clave_[16];
    uint8_t mac_[6] = {};
    uint32_t ip_ = 0;
    uint32_t id_ = 0;
    uint16_t contador_;
    Udp udp_;

    // Manda un paquete y devuelve los datos descifrados de la respuesta.
    // Si el equipo contesta con un código de error, devuelve false y, si "sin_dato" no es nulo,
    // lo marca (lo usa "leer lo aprendido" mientras todavía no se apretó ningún botón).
    bool Pedir(uint16_t tipo, const Bytes& datos, Bytes& resp, bool* sin_dato = nullptr) {
        if (!udp_.ok()) {
            error = "sin memoria para la conexión";
            return false;
        }
        contador_ = ((contador_ + 1) | 0x8000) & 0xFFFF;
        Bytes paq(0x38, 0);
        static const uint8_t kMagia[8] = {0x5a, 0xa5, 0xaa, 0x55, 0x5a, 0xa5, 0xaa, 0x55};
        memcpy(paq.data(), kMagia, 8);
        Poner16(&paq[0x24], c_.devtype);
        Poner16(&paq[0x26], tipo);
        Poner16(&paq[0x28], contador_);
        for (int i = 0; i < 6; i++)
            paq[0x2A + i] = mac_[5 - i];
        for (int i = 0; i < 4; i++)
            paq[0x30 + i] = (id_ >> (8 * i)) & 0xFF;
        Poner16(&paq[0x34], Suma(datos.data(), datos.size()));
        Bytes plano(datos);
        plano.resize((plano.size() + 15) / 16 * 16, 0);
        Bytes cifrado(plano.size());
        if (!Aes(clave_, plano.data(), plano.size(), cifrado.data(), true)) {
            error = "falla al cifrar";
            return false;
        }
        paq.insert(paq.end(), cifrado.begin(), cifrado.end());
        Poner16(&paq[0x20], Suma(paq.data(), paq.size()));

        for (int intento = 0; intento < 3; intento++) {
            if (!udp_.Mandar(paq, ip_))
                continue;
            const int64_t limite = AhoraMs() + 1500;
            while (AhoraMs() < limite) {
                Bytes r;
                uint32_t de = 0;
                if (udp_.Recibir(r, (int)(limite - AhoraMs()), &de) == 0)
                    break;
                if (de != ip_ || r.size() < 0x38)
                    continue;
                const int16_t codigo = (int16_t)(r[0x22] | (r[0x23] << 8));
                if (codigo != 0) {
                    if (sin_dato)
                        *sin_dato = true;
                    else
                        error = "el Broadlink respondió con error " + std::to_string(codigo);
                    return false;
                }
                const size_t n = (r.size() - 0x38) / 16 * 16;
                resp.resize(n);
                if (n > 0 && !Aes(clave_, r.data() + 0x38, n, resp.data(), false)) {
                    error = "falla al descifrar";
                    return false;
                }
                return true;
            }
        }
        error = "no responde en " + c_.ip + " (¿está enchufado? ¿cambió la IP?)";
        return false;
    }
};

std::string IpLocal() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (netif == nullptr || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0)
        return "";
    char buf[16];
    esp_ip4addr_ntoa(&info.ip, buf, sizeof(buf));
    return buf;
}

}  // namespace

bool EsRm4(int devtype) { return devtype >= 0x5000; }

std::string Validar(const Control& c) {
    in_addr a;
    if (c.ip.empty() || inet_pton(AF_INET, c.ip.c_str(), &a) != 1)
        return "falta la IP del Broadlink";
    uint8_t mac[6];
    if (!LeerMac(c.mac, mac))
        return "falta la MAC del Broadlink (se completa con Buscar)";
    if (c.devtype <= 0 || c.devtype > 0xFFFF)
        return "falta el tipo de Broadlink (se completa con Buscar)";
    return "";
}

std::vector<Encontrado> Buscar(int ms, const std::string& ip_pedida) {
    std::vector<Encontrado> lista;
    Udp udp;
    if (!udp.ok())
        return lista;
    const std::string ip = IpLocal();
    in_addr local = {};
    inet_pton(AF_INET, ip.c_str(), &local);

    Bytes p(0x30, 0);
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    int32_t zona = -3;  // Argentina (UTC-3)
    memcpy(&p[0x08], &zona, 4);
    Poner16(&p[0x0C], tm.tm_year + 1900);
    p[0x0E] = tm.tm_min;
    p[0x0F] = tm.tm_hour;
    p[0x10] = tm.tm_year % 100;
    p[0x11] = tm.tm_wday == 0 ? 7 : tm.tm_wday;
    p[0x12] = tm.tm_mday;
    p[0x13] = tm.tm_mon + 1;
    const uint32_t ip_local = local.s_addr;  // orden de red: a.b.c.d
    for (int i = 0; i < 4; i++)
        p[0x18 + i] = (ip_local >> (8 * (3 - i))) & 0xFF;  // al revés: d.c.b.a
    Poner16(&p[0x1C], udp.puerto());
    p[0x26] = 6;
    Poner16(&p[0x20], Suma(p.data(), p.size()));

    const int64_t limite = AhoraMs() + ms;
    int64_t proximo_envio = 0;
    while (AhoraMs() < limite) {
        if (AhoraMs() >= proximo_envio) {
            in_addr destino;
            if (ip_pedida.empty() || inet_pton(AF_INET, ip_pedida.c_str(), &destino) != 1)
                destino.s_addr = htonl(INADDR_BROADCAST);
            udp.Mandar(p, destino.s_addr);
            proximo_envio = AhoraMs() + 1000;
        }
        Bytes r;
        uint32_t de = 0;
        int espera = (int)std::min<int64_t>(proximo_envio, limite) - (int)AhoraMs();
        if (udp.Recibir(r, std::max(espera, 1), &de) == 0 || r.size() < 0x80)
            continue;
        Encontrado e;
        e.control.devtype = r[0x34] | (r[0x35] << 8);
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", r[0x3F], r[0x3E], r[0x3D],
                 r[0x3C], r[0x3B], r[0x3A]);
        e.control.mac = mac;
        char ipb[16];
        in_addr a;
        a.s_addr = de;
        inet_ntop(AF_INET, &a, ipb, sizeof(ipb));
        e.control.ip = ipb;
        const char* nombre = (const char*)&r[0x40];
        e.nombre.assign(nombre, strnlen(nombre, 0x3F));
        e.bloqueado = r[0x7F] != 0;
        switch (e.control.devtype) {
            case 0x2787:
            case 0x2712:
            case 0x272a:
            case 0x273d:
            case 0x277c:
            case 0x2783:
                e.modelo = "RM pro";
                break;
            case 0x520c:
            case 0x5209:
            case 0x520d:
            case 0x51da:
            case 0x6070:
            case 0x610e:
                e.modelo = "RM4 mini";
                break;
            case 0x520b:
            case 0x5213:
            case 0x5218:
            case 0x6026:
            case 0x6184:
            case 0x61a2:
                e.modelo = "RM4 pro";
                break;
            default:
                e.modelo = EsRm4(e.control.devtype) ? "RM4" : "RM";
                break;
        }
        bool repetido = false;
        for (auto& x : lista)
            repetido = repetido || x.control.mac == e.control.mac;
        if (!repetido && lista.size() < 10)
            lista.push_back(e);
    }
    return lista;
}

std::string Enviar(const Control& c, const std::vector<uint8_t>& codigo) {
    std::string err = Validar(c);
    if (!err.empty())
        return err;
    if (codigo.size() < 4)
        return "el botón no tiene código (aprendelo de nuevo)";
    Sesion s(c);
    Bytes resp;
    if (!s.Autenticar() || !s.Orden(kOrdenEnviar, codigo, resp))
        return s.error.empty() ? "no se pudo mandar" : s.error;
    return "";
}

std::string Aprender(const Control& c, int ms, std::vector<uint8_t>& codigo) {
    std::string err = Validar(c);
    if (!err.empty())
        return err;
    Sesion s(c);
    Bytes resp;
    if (!s.Autenticar() || !s.Orden(kOrdenAprender, {}, resp))
        return s.error.empty() ? "no se pudo poner a aprender" : s.error;
    const int64_t limite = AhoraMs() + ms;
    while (AhoraMs() < limite) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        bool sin_dato = false;
        Bytes d;
        if (!s.Orden(kOrdenLeerAprendido, {}, d, &sin_dato)) {
            if (sin_dato)
                continue;  // todavía no se apretó nada
            return s.error.empty() ? "se cortó mientras aprendía" : s.error;
        }
        if (d.size() < 4 || d[0] == 0)
            continue;
        // Recortar el relleno: el largo del código está en los bytes 2 y 3
        const size_t largo = 4 + (d[2] | (d[3] << 8));
        if (largo < d.size())
            d.resize(largo);
        codigo = d;
        ESP_LOGI(TAG, "Aprendido un código de %u bytes (tipo 0x%02x)", (unsigned)d.size(), d[0]);
        return "";
    }
    return "no llegó ninguna señal (apuntá el control al Broadlink, de cerca, y apretá el botón)";
}

}  // namespace broadlink
