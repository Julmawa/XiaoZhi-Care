// Protocolo local de Tuya (3.3, 3.4 y 3.5). Ver tuya_local.h.
//
// Tramas:
//   3.3 / 3.4: 000055AA | secuencia | comando | largo | [código] datos | CRC32 (3.3) o HMAC-SHA256
//   (3.4) | 0000AA55
//              datos cifrados con AES-128-ECB (relleno PKCS7). 3.3 usa la clave local siempre;
//              3.4 negocia antes una clave de sesión.
//   3.5:       00006699 | 0000 | secuencia | comando | largo | IV(12) | AES-128-GCM(datos) |
//   tag(16) | 00009966
//              (la cabecera desde el byte 4 va como dato asociado). También negocia clave de
//              sesión.

#include "tuya_local.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <psa/crypto.h>

#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>

#define TAG "Tuya"

namespace tuya {
namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint32_t kPrefijo55 = 0x000055AA;
constexpr uint32_t kSufijo55 = 0x0000AA55;
constexpr uint32_t kPrefijo66 = 0x00006699;
constexpr uint32_t kSufijo66 = 0x00009966;
constexpr int kPuerto = 6668;
constexpr size_t kMaxTrama = 4096;

enum : uint32_t {
    kNegInicio = 3,
    kNegRespuesta = 4,
    kNegFin = 5,
    kControl = 7,
    kEstado = 8,
    kLatido = 9,
    kConsulta = 10,
    kControlNuevo = 13,
    kConsultaNueva = 16,
};

// md5("yGAdlopoPVldABfn"): clave con la que los equipos cifran sus anuncios por UDP
const uint8_t kClaveUdp[16] = {0x6c, 0x1e, 0xc8, 0xe2, 0xbb, 0x9b, 0xb5, 0x9a,
                               0xb5, 0x0b, 0x0d, 0xaf, 0x64, 0x9b, 0x41, 0x0a};

void Poner32(Bytes& b, uint32_t v) {
    b.push_back(v >> 24);
    b.push_back(v >> 16);
    b.push_back(v >> 8);
    b.push_back(v);
}

uint32_t Leer32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

uint32_t Crc32(const uint8_t* d, size_t n) {
    uint32_t c = 0xFFFFFFFF;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320 & (0u - (c & 1)));
    }
    return ~c;
}

int64_t AhoraMs() { return esp_timer_get_time() / 1000; }

// ---------------------------------------------------------------------------- Cifrado (PSA)
class Llave {
public:
    Llave(const uint8_t* clave, size_t largo, psa_key_type_t tipo, psa_algorithm_t alg,
          psa_key_usage_t uso) {
        if (psa_crypto_init() != PSA_SUCCESS)
            return;
        psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&a, tipo);
        psa_set_key_bits(&a, largo * 8);
        psa_set_key_algorithm(&a, alg);
        psa_set_key_usage_flags(&a, uso);
        if (psa_import_key(&a, clave, largo, &id_) != PSA_SUCCESS)
            id_ = 0;
        psa_reset_key_attributes(&a);
    }
    ~Llave() {
        if (id_ != 0)
            psa_destroy_key(id_);
    }
    Llave(const Llave&) = delete;
    Llave& operator=(const Llave&) = delete;
    psa_key_id_t id() const { return id_; }

private:
    psa_key_id_t id_ = 0;
};

// Un bloque con CBC e IV en cero es lo mismo que ECB (por si ECB no está habilitado en PSA)
bool BloqueCbc(psa_key_id_t id, const uint8_t* in, uint8_t* out, bool cifrar) {
    static const uint8_t kCeros[16] = {};
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    psa_status_t s = cifrar ? psa_cipher_encrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING)
                            : psa_cipher_decrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING);
    size_t l1 = 0, l2 = 0;
    if (s == PSA_SUCCESS)
        s = psa_cipher_set_iv(&op, kCeros, 16);
    if (s == PSA_SUCCESS)
        s = psa_cipher_update(&op, in, 16, out, 16, &l1);
    if (s == PSA_SUCCESS)
        s = psa_cipher_finish(&op, out + l1, 16 - l1, &l2);
    psa_cipher_abort(&op);
    return s == PSA_SUCCESS && l1 + l2 == 16;
}

bool AesEcb(const uint8_t* clave, const uint8_t* in, size_t n, uint8_t* out, bool cifrar) {
    if (n % 16 != 0)
        return false;
    const psa_key_usage_t uso = cifrar ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT;
    {
        Llave k(clave, 16, PSA_KEY_TYPE_AES, PSA_ALG_ECB_NO_PADDING, uso);
        if (k.id() != 0) {
            size_t l = 0;
            psa_status_t s =
                cifrar ? psa_cipher_encrypt(k.id(), PSA_ALG_ECB_NO_PADDING, in, n, out, n, &l)
                       : psa_cipher_decrypt(k.id(), PSA_ALG_ECB_NO_PADDING, in, n, out, n, &l);
            if (s == PSA_SUCCESS && l == n)
                return true;
        }
    }
    Llave k(clave, 16, PSA_KEY_TYPE_AES, PSA_ALG_CBC_NO_PADDING, uso);
    if (k.id() == 0)
        return false;
    for (size_t i = 0; i < n; i += 16) {
        if (!BloqueCbc(k.id(), in + i, out + i, cifrar))
            return false;
    }
    return true;
}

Bytes CifrarEcb(const uint8_t* clave, const Bytes& plano) {
    Bytes b(plano);
    size_t relleno = 16 - b.size() % 16;
    b.insert(b.end(), relleno, (uint8_t)relleno);
    Bytes out(b.size());
    if (!AesEcb(clave, b.data(), b.size(), out.data(), true))
        return {};
    return out;
}

bool DescifrarEcb(const uint8_t* clave, const uint8_t* in, size_t n, Bytes& out) {
    if (n == 0 || n % 16 != 0)
        return false;
    out.resize(n);
    if (!AesEcb(clave, in, n, out.data(), false))
        return false;
    uint8_t r = out.back();
    if (r == 0 || r > 16 || r > out.size())
        return false;
    for (size_t i = out.size() - r; i < out.size(); i++) {
        if (out[i] != r)
            return false;
    }
    out.resize(out.size() - r);
    return true;
}

bool Hmac(const uint8_t* clave, size_t largo_clave, const uint8_t* d, size_t n, uint8_t out[32]) {
    Llave k(clave, largo_clave, PSA_KEY_TYPE_HMAC, PSA_ALG_HMAC(PSA_ALG_SHA_256),
            PSA_KEY_USAGE_SIGN_MESSAGE);
    size_t l = 0;
    return k.id() != 0 &&
           psa_mac_compute(k.id(), PSA_ALG_HMAC(PSA_ALG_SHA_256), d, n, out, 32, &l) ==
               PSA_SUCCESS &&
           l == 32;
}

// out = cifrado || tag(16)
bool GcmCifrar(const uint8_t* clave, const uint8_t* iv, const uint8_t* aad, size_t naad,
               const uint8_t* d, size_t n, Bytes& out) {
    Llave k(clave, 16, PSA_KEY_TYPE_AES, PSA_ALG_GCM, PSA_KEY_USAGE_ENCRYPT);
    if (k.id() == 0)
        return false;
    out.resize(n + 16);
    size_t l = 0;
    psa_status_t s =
        psa_aead_encrypt(k.id(), PSA_ALG_GCM, iv, 12, aad, naad, d, n, out.data(), out.size(), &l);
    if (s != PSA_SUCCESS)
        return false;
    out.resize(l);
    return true;
}

// d = cifrado || tag(16)
bool GcmDescifrar(const uint8_t* clave, const uint8_t* iv, const uint8_t* aad, size_t naad,
                  const uint8_t* d, size_t n, Bytes& out) {
    if (n < 16)
        return false;
    Llave k(clave, 16, PSA_KEY_TYPE_AES, PSA_ALG_GCM, PSA_KEY_USAGE_DECRYPT);
    if (k.id() == 0)
        return false;
    out.resize(n);
    size_t l = 0;
    psa_status_t s =
        psa_aead_decrypt(k.id(), PSA_ALG_GCM, iv, 12, aad, naad, d, n, out.data(), out.size(), &l);
    if (s != PSA_SUCCESS)
        return false;
    out.resize(l);
    return true;
}

// ---------------------------------------------------------------------------- Tramas
// Saca el código de respuesta (4 bytes: 00 00 00 0x) si está al principio.
void QuitarCodigo(Bytes& d) {
    if (d.size() >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] < 0x20)
        d.erase(d.begin(), d.begin() + 4);
}

// Saca la cabecera de versión ("3.4" + 12 bytes) si está.
void QuitarVersion(Bytes& d) {
    if (d.size() >= 15 && d[0] == '3' && d[1] == '.')
        d.erase(d.begin(), d.begin() + 15);
}

// Analiza una trama al principio de "d". Devuelve 0 si falta recibir más, -1 si no es válida
// (descartar *usado bytes) o 1 si está bien. En 55AA "carga" queda sin descifrar; en 6699
// descifrada.
int AnalizarTrama(const uint8_t* d, size_t n, const uint8_t* clave, bool con_hmac, size_t* usado,
                  uint32_t* cmd, Bytes* carga, bool* es_6699) {
    *usado = 0;
    if (n < 4)
        return 0;
    const uint32_t prefijo = Leer32(d);
    if (prefijo == kPrefijo55) {
        if (n < 16)
            return 0;
        const uint32_t largo = Leer32(d + 12);
        const size_t cola = con_hmac ? 32 : 4;
        if (largo < cola + 4 || largo > kMaxTrama) {
            *usado = 4;
            return -1;
        }
        const size_t total = 16 + largo;
        if (n < total)
            return 0;
        *usado = total;
        if (Leer32(d + total - 4) != kSufijo55)
            return -1;
        const size_t fin_datos = total - 4 - cola;
        if (con_hmac) {
            uint8_t h[32];
            if (!Hmac(clave, 16, d, fin_datos, h) || memcmp(h, d + fin_datos, 32) != 0) {
                ESP_LOGW(TAG, "HMAC incorrecto (¿clave equivocada?)");
                return -1;
            }
        } else if (Crc32(d, fin_datos) != Leer32(d + fin_datos)) {
            ESP_LOGW(TAG, "CRC incorrecto");
            return -1;
        }
        *cmd = Leer32(d + 8);
        carga->assign(d + 16, d + fin_datos);
        *es_6699 = false;
        return 1;
    }
    if (prefijo == kPrefijo66) {
        if (n < 18)
            return 0;
        const uint32_t largo = Leer32(d + 14);
        if (largo < 28 || largo > kMaxTrama) {
            *usado = 4;
            return -1;
        }
        const size_t total = 18 + largo + 4;
        if (n < total)
            return 0;
        *usado = total;
        if (Leer32(d + total - 4) != kSufijo66)
            return -1;
        if (!GcmDescifrar(clave, d + 18, d + 4, 14, d + 30, largo - 12, *carga)) {
            ESP_LOGW(TAG, "No se pudo descifrar (GCM; ¿clave equivocada?)");
            return -1;
        }
        *cmd = Leer32(d + 10);
        *es_6699 = true;
        return 1;
    }
    // Basura: avanzar hasta el próximo posible prefijo
    *usado = 1;
    return -1;
}

// ---------------------------------------------------------------------------- Conexión
class Sesion {
public:
    explicit Sesion(const Equipo& e) : e_(e) {
        memcpy(clave_, e.clave.data(), 16);
        if (e.version == "3.5") {
            v_ = 35;
        } else if (e.version == "3.4") {
            v_ = 34;
        } else {
            v_ = 33;
        }
    }
    ~Sesion() {
        if (sock_ >= 0)
            close(sock_);
    }

    std::string error;

    bool Conectar(int ms) {
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (sock_ < 0) {
            error = "sin memoria para la conexión";
            return false;
        }
        sockaddr_in dir = {};
        dir.sin_family = AF_INET;
        dir.sin_port = htons(kPuerto);
        if (inet_pton(AF_INET, e_.ip.c_str(), &dir.sin_addr) != 1) {
            error = "IP inválida";
            return false;
        }
        int flags = fcntl(sock_, F_GETFL, 0);
        fcntl(sock_, F_SETFL, flags | O_NONBLOCK);
        int r = connect(sock_, (sockaddr*)&dir, sizeof(dir));
        if (r != 0 && errno != EINPROGRESS) {
            error = "no responde en " + e_.ip;
            return false;
        }
        if (r != 0) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(sock_, &w);
            timeval tv = {ms / 1000, (ms % 1000) * 1000};
            if (select(sock_ + 1, nullptr, &w, nullptr, &tv) <= 0) {
                error = "no responde en " + e_.ip + " (¿está con corriente? ¿cambió la IP?)";
                return false;
            }
            int so = 0;
            socklen_t l = sizeof(so);
            getsockopt(sock_, SOL_SOCKET, SO_ERROR, &so, &l);
            if (so != 0) {
                error = "rechazó la conexión en " + e_.ip +
                        " (¿es la IP correcta? ¿hay otra app conectada?)";
                return false;
            }
        }
        fcntl(sock_, F_SETFL, flags & ~O_NONBLOCK);
        int uno = 1;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, &uno, sizeof(uno));
        timeval tv = {3, 0};
        setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        return true;
    }

    // Negociación de la clave de sesión (3.4 y 3.5)
    bool Negociar() {
        if (v_ < 34)
            return true;
        static const char kHex[] = "0123456789abcdef";
        uint8_t local[16];
        esp_fill_random(local, sizeof(local));
        for (auto& c : local)
            c = kHex[c & 15];

        if (!Enviar(kNegInicio, Bytes(local, local + 16)))
            return false;
        Bytes resp;
        if (!Recibir(kNegRespuesta, 3000, true, resp)) {
            if (error.empty())
                error = "no contestó la negociación (¿clave local o versión equivocada?)";
            return false;
        }
        if (resp.size() % 16 == 4)
            resp.erase(resp.begin(), resp.begin() + 4);
        if (resp.size() < 48) {
            error = "respuesta de negociación rara";
            return false;
        }
        uint8_t esperado[32];
        if (!Hmac(clave_, 16, local, 16, esperado) || memcmp(esperado, resp.data() + 16, 32) != 0) {
            error = "la clave local no coincide";
            return false;
        }
        const uint8_t* remoto = resp.data();
        uint8_t fin[32];
        if (!Hmac(clave_, 16, remoto, 16, fin) || !Enviar(kNegFin, Bytes(fin, fin + 32))) {
            if (error.empty())
                error = "no se pudo terminar la negociación";
            return false;
        }
        uint8_t x[16];
        for (int i = 0; i < 16; i++)
            x[i] = local[i] ^ remoto[i];
        if (v_ == 34) {
            if (!AesEcb(clave_, x, 16, sesion_, true))
                return false;
        } else {
            Bytes c;
            if (!GcmCifrar(clave_, local, nullptr, 0, x, 16, c) || c.size() < 16)
                return false;
            memcpy(sesion_, c.data(), 16);
        }
        negociada_ = true;
        return true;
    }

    // Pide el estado. Devuelve el JSON de los datos ({"1":true,...}) o vacío.
    bool PedirEstado(Resultado& r) {
        const time_t t = time(nullptr);
        std::string json;
        uint32_t cmd;
        if (v_ == 33) {
            cmd = kConsulta;
            json = "{\"gwId\":\"" + e_.dev_id + "\",\"devId\":\"" + e_.dev_id + "\",\"uid\":\"" +
                   e_.dev_id + "\",\"t\":\"" + std::to_string((long long)t) + "\"}";
        } else {
            cmd = kConsultaNueva;
            json = "{}";
        }
        if (!Enviar(cmd, Bytes(json.begin(), json.end())))
            return false;
        return EsperarDatos(3500, false, r);
    }

    bool PedirCambio(bool encender, Resultado& r) {
        const time_t t = time(nullptr);
        const std::string dps =
            "{\"" + std::to_string(e_.dp) + "\":" + (encender ? "true" : "false") + "}";
        std::string json;
        uint32_t cmd;
        if (v_ == 33) {
            cmd = kControl;
            json = "{\"devId\":\"" + e_.dev_id + "\",\"uid\":\"" + e_.dev_id + "\",\"t\":\"" +
                   std::to_string((long long)t) + "\",\"dps\":" + dps + "}";
        } else {
            cmd = kControlNuevo;
            json = "{\"protocol\":5,\"t\":" + std::to_string((long long)t) +
                   ",\"data\":{\"dps\":" + dps + "}}";
        }
        if (!Enviar(cmd, Bytes(json.begin(), json.end())))
            return false;
        return EsperarDatos(2500, true, r);
    }

private:
    const Equipo& e_;
    int v_ = 33;
    int sock_ = -1;
    uint32_t seq_ = 1;
    uint8_t clave_[16];
    uint8_t sesion_[16];
    bool negociada_ = false;
    Bytes buf_;

    const uint8_t* ClaveActual() const { return negociada_ ? sesion_ : clave_; }

    static bool SinCabecera(uint32_t cmd) {
        return cmd == kConsulta || cmd == kConsultaNueva || cmd == kLatido || cmd == kNegInicio ||
               cmd == kNegRespuesta || cmd == kNegFin;
    }

    Bytes CabeceraVersion() const {
        Bytes b = {'3', '.', (uint8_t)('0' + v_ % 10)};
        b.insert(b.end(), 12, 0);
        return b;
    }

    bool Enviar(uint32_t cmd, const Bytes& plano) {
        Bytes m;
        if (v_ == 35) {
            Bytes datos = SinCabecera(cmd) ? Bytes() : CabeceraVersion();
            datos.insert(datos.end(), plano.begin(), plano.end());
            Poner32(m, kPrefijo66);
            m.push_back(0);
            m.push_back(0);
            Poner32(m, seq_++);
            Poner32(m, cmd);
            Poner32(m, 12 + datos.size() + 16);
            uint8_t iv[12];
            esp_fill_random(iv, sizeof(iv));
            Bytes c;
            if (!GcmCifrar(ClaveActual(), iv, m.data() + 4, 14, datos.data(), datos.size(), c)) {
                error = "falla al cifrar";
                return false;
            }
            m.insert(m.end(), iv, iv + 12);
            m.insert(m.end(), c.begin(), c.end());
            Poner32(m, kSufijo66);
        } else {
            Bytes carga;
            if (v_ == 34) {
                Bytes datos = SinCabecera(cmd) ? Bytes() : CabeceraVersion();
                datos.insert(datos.end(), plano.begin(), plano.end());
                carga = CifrarEcb(ClaveActual(), datos);
            } else {
                carga = SinCabecera(cmd) ? Bytes() : CabeceraVersion();
                Bytes c = CifrarEcb(clave_, plano);
                if (c.empty())
                    carga.clear();
                else
                    carga.insert(carga.end(), c.begin(), c.end());
            }
            if (carga.empty()) {
                error = "falla al cifrar";
                return false;
            }
            const size_t cola = v_ == 34 ? 32 : 4;
            Poner32(m, kPrefijo55);
            Poner32(m, seq_++);
            Poner32(m, cmd);
            Poner32(m, carga.size() + cola + 4);
            m.insert(m.end(), carga.begin(), carga.end());
            if (v_ == 34) {
                uint8_t h[32];
                if (!Hmac(ClaveActual(), 16, m.data(), m.size(), h)) {
                    error = "falla al firmar";
                    return false;
                }
                m.insert(m.end(), h, h + 32);
            } else {
                Poner32(m, Crc32(m.data(), m.size()));
            }
            Poner32(m, kSufijo55);
        }
        size_t enviado = 0;
        while (enviado < m.size()) {
            int r = send(sock_, m.data() + enviado, m.size() - enviado, 0);
            if (r <= 0) {
                error = "se cortó la conexión al enviar";
                return false;
            }
            enviado += r;
        }
        return true;
    }

    // Espera un mensaje (cmd = 0: cualquiera) y lo devuelve descifrado.
    bool Recibir(uint32_t cmd_buscado, int ms, bool binario, Bytes& out,
                 uint32_t* cmd_recibido = nullptr) {
        const int64_t limite = AhoraMs() + ms;
        while (true) {
            // ¿Hay una trama completa en el buffer?
            while (!buf_.empty()) {
                size_t usado = 0;
                uint32_t cmd = 0;
                Bytes carga;
                bool es_6699 = false;
                int r = AnalizarTrama(buf_.data(), buf_.size(), ClaveActual(), v_ == 34, &usado,
                                      &cmd, &carga, &es_6699);
                if (r == 0)
                    break;
                buf_.erase(buf_.begin(), buf_.begin() + usado);
                if (r < 0)
                    continue;
                if (cmd_buscado != 0 && cmd != cmd_buscado)
                    continue;
                if (!Decodificar(carga, es_6699, binario, out))
                    continue;
                if (cmd_recibido)
                    *cmd_recibido = cmd;
                return true;
            }
            const int64_t falta = limite - AhoraMs();
            if (falta <= 0)
                return false;
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(sock_, &rd);
            timeval tv = {(long)(falta / 1000), (long)((falta % 1000) * 1000)};
            if (select(sock_ + 1, &rd, nullptr, nullptr, &tv) <= 0)
                return false;
            uint8_t tmp[512];
            int n = recv(sock_, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                error = "el equipo cortó la conexión (¿clave local o versión equivocada?)";
                return false;
            }
            if (buf_.size() + n > 2 * kMaxTrama)
                buf_.clear();
            buf_.insert(buf_.end(), tmp, tmp + n);
        }
    }

    bool Decodificar(Bytes& carga, bool es_6699, bool binario, Bytes& out) {
        if (es_6699) {
            out = std::move(carga);
            if (binario)
                return true;
            QuitarCodigo(out);
            QuitarVersion(out);
            return true;
        }
        QuitarCodigo(carga);
        if (!binario)
            QuitarVersion(carga);  // 3.3: la cabecera de versión va fuera del cifrado
        if (carga.empty()) {
            out.clear();
            return true;
        }
        if (carga.size() % 16 == 0) {
            if (!DescifrarEcb(ClaveActual(), carga.data(), carga.size(), out)) {
                ESP_LOGW(TAG, "No se pudo descifrar (¿clave equivocada?)");
                return false;
            }
            if (!binario)
                QuitarVersion(out);  // 3.4: va dentro del cifrado
            return true;
        }
        out = std::move(carga);  // sin cifrar
        return true;
    }

    // Lee mensajes hasta encontrar uno con los datos ("dps"). Si "con_dp", tiene que traer el
    // nuestro.
    bool EsperarDatos(int ms, bool con_dp, Resultado& r) {
        const int64_t limite = AhoraMs() + ms;
        while (true) {
            const int64_t falta = limite - AhoraMs();
            if (falta <= 0)
                return false;
            Bytes d;
            if (!Recibir(0, (int)falta, false, d))
                return false;
            // A veces queda algo antes del JSON
            size_t inicio = 0;
            while (inicio < d.size() && inicio < 24 && d[inicio] != '{')
                inicio++;
            if (inicio >= d.size() || d[inicio] != '{')
                continue;
            std::string texto(d.begin() + inicio, d.end());
            cJSON* raiz = cJSON_Parse(texto.c_str());
            if (raiz == nullptr) {
                ESP_LOGW(TAG, "Respuesta no es JSON: %.60s", texto.c_str());
                continue;
            }
            const cJSON* dps = cJSON_GetObjectItemCaseSensitive(raiz, "dps");
            if (!cJSON_IsObject(dps)) {
                dps = cJSON_GetObjectItemCaseSensitive(
                    cJSON_GetObjectItemCaseSensitive(raiz, "data"), "dps");
            }
            if (!cJSON_IsObject(dps)) {
                ESP_LOGI(TAG, "Mensaje sin datos: %.80s", texto.c_str());
                cJSON_Delete(raiz);
                continue;
            }
            const cJSON* v = cJSON_GetObjectItemCaseSensitive(dps, std::to_string(e_.dp).c_str());
            if (con_dp && !cJSON_IsBool(v)) {
                cJSON_Delete(raiz);
                continue;
            }
            char* txt = cJSON_PrintUnformatted(dps);
            if (txt) {
                r.dps = txt;
                cJSON_free(txt);
            }
            r.ok = true;
            r.tiene_estado = cJSON_IsBool(v);
            r.encendido = cJSON_IsTrue(v);
            cJSON_Delete(raiz);
            return true;
        }
    }
};

// -1 consultar, 0 apagar, 1 prender
Resultado Operar(const Equipo& e, int accion) {
    Resultado r;
    r.error = Validar(e);
    if (!r.error.empty())
        return r;
    Sesion s(e);
    if (!s.Conectar(3000) || !s.Negociar()) {
        r.error = s.error.empty() ? "no se pudo conectar" : s.error;
        return r;
    }
    if (accion >= 0 && s.PedirCambio(accion == 1, r) && r.tiene_estado)
        return r;
    if (accion >= 0 && !s.error.empty()) {
        r.error = s.error;
        return r;
    }
    // No mandó el estado nuevo por su cuenta: preguntarlo
    Resultado q;
    if (s.PedirEstado(q))
        return q;
    q.error = s.error.empty() ? "no contestó (¿versión o clave local equivocada?)" : s.error;
    return q;
}

}  // namespace

std::string Validar(const Equipo& e) {
    if (e.dev_id.empty() || e.dev_id.size() > 40)
        return "falta el ID del equipo";
    for (char c : e.dev_id) {
        if (!isalnum((unsigned char)c))
            return "el ID sólo lleva letras y números";
    }
    in_addr a;
    if (e.ip.empty() || inet_pton(AF_INET, e.ip.c_str(), &a) != 1)
        return "falta la IP (por ejemplo 192.168.1.50)";
    if (e.clave.size() != 16)
        return "la clave local tiene que tener 16 caracteres";
    if (e.version != "3.3" && e.version != "3.4" && e.version != "3.5")
        return "versión desconocida (3.3, 3.4 o 3.5)";
    if (e.dp < 1 || e.dp > 255)
        return "número de dato inválido";
    return "";
}

Resultado Consultar(const Equipo& equipo) { return Operar(equipo, -1); }

Resultado Cambiar(const Equipo& equipo, bool encender) { return Operar(equipo, encender ? 1 : 0); }

std::string DetectarVersion(const Equipo& equipo, Resultado* resultado) {
    std::string ultimo_error;
    for (const char* v : {"3.4", "3.5", "3.3"}) {
        Equipo e = equipo;
        e.version = v;
        Resultado r = Consultar(e);
        if (r.ok) {
            if (resultado)
                *resultado = r;
            return v;
        }
        ultimo_error = r.error;
        if (ultimo_error.find("no responde") != std::string::npos)
            break;  // no tiene sentido seguir
    }
    if (resultado) {
        resultado->ok = false;
        resultado->error = ultimo_error;
    }
    return "";
}

std::vector<Encontrado> Buscar(int ms) {
    std::vector<Encontrado> lista;
    const int puertos[] = {6666, 6667, 7000};
    int socks[3] = {-1, -1, -1};
    int mayor = -1;
    for (int i = 0; i < 3; i++) {
        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0)
            continue;
        int uno = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &uno, sizeof(uno));
        sockaddr_in dir = {};
        dir.sin_family = AF_INET;
        dir.sin_port = htons(puertos[i]);
        dir.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, (sockaddr*)&dir, sizeof(dir)) != 0) {
            close(s);
            continue;
        }
        socks[i] = s;
        if (s > mayor)
            mayor = s;
    }
    if (mayor < 0)
        return lista;

    const int64_t limite = AhoraMs() + ms;
    std::vector<uint8_t> buf(1024);
    while (true) {
        const int64_t falta = limite - AhoraMs();
        if (falta <= 0)
            break;
        fd_set rd;
        FD_ZERO(&rd);
        for (int s : socks) {
            if (s >= 0)
                FD_SET(s, &rd);
        }
        timeval tv = {(long)(falta / 1000), (long)((falta % 1000) * 1000)};
        if (select(mayor + 1, &rd, nullptr, nullptr, &tv) <= 0)
            break;
        for (int s : socks) {
            if (s < 0 || !FD_ISSET(s, &rd))
                continue;
            int n = recv(s, buf.data(), buf.size(), 0);
            if (n <= 0)
                continue;
            size_t usado;
            uint32_t cmd;
            Bytes carga, plano;
            bool es_6699 = false;
            if (AnalizarTrama(buf.data(), n, kClaveUdp, false, &usado, &cmd, &carga, &es_6699) != 1)
                continue;
            QuitarCodigo(carga);
            if (!es_6699 && carga.size() % 16 == 0 && !carga.empty() && carga[0] != '{') {
                if (!DescifrarEcb(kClaveUdp, carga.data(), carga.size(), plano))
                    continue;
            } else {
                plano = std::move(carga);
            }
            size_t inicio = 0;
            while (inicio < plano.size() && plano[inicio] != '{')
                inicio++;
            if (inicio >= plano.size())
                continue;
            std::string texto(plano.begin() + inicio, plano.end());
            cJSON* raiz = cJSON_Parse(texto.c_str());
            const cJSON* id = cJSON_GetObjectItemCaseSensitive(raiz, "gwId");
            const cJSON* ip = cJSON_GetObjectItemCaseSensitive(raiz, "ip");
            const cJSON* ver = cJSON_GetObjectItemCaseSensitive(raiz, "version");
            if (cJSON_IsString(id) && cJSON_IsString(ip)) {
                Encontrado f{id->valuestring, ip->valuestring,
                             cJSON_IsString(ver) ? ver->valuestring : ""};
                bool repetido = false;
                for (auto& x : lista) {
                    if (x.dev_id == f.dev_id) {
                        x = f;
                        repetido = true;
                    }
                }
                if (!repetido && lista.size() < 20)
                    lista.push_back(f);
            }
            cJSON_Delete(raiz);
        }
    }
    for (int s : socks) {
        if (s >= 0)
            close(s);
    }
    return lista;
}

}  // namespace tuya
