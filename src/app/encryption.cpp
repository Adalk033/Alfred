// ============================================================================
// encryption.cpp - Encriptacion AES-256-GCM con OpenSSL
// ============================================================================
// Sin OpenSSL, los registros cifrados se rechazan de forma explicita.
// ============================================================================
#include "alfred/encryption.h"
#include "alfred/logger.h"

#include <fstream>
#include <sstream>
#include <cstring>
#include <random>
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <cstdint>
#include <iterator>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#ifndef ALFRED_NO_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#endif

namespace alfred {

// Un envelope GCM legado contiene al menos 12 bytes de IV y 16 de tag.
// Este reconocimiento no requiere OpenSSL ni interpreta texto arbitrario.
static bool looks_like_legacy_envelope(const std::string& text) {
    if (text.size() < 40 || text.size() % 4 != 0) return false;
    auto base64_value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    size_t padding = 0;
    if (text.back() == '=') ++padding;
    if (text[text.size() - 2] == '=') ++padding;
    for (size_t i = 0; i < text.size() - padding; ++i)
        if (base64_value(text[i]) < 0) return false;
    if (padding == 1 && (base64_value(text[text.size() - 2]) & 3) != 0) return false;
    if (padding == 2 && (base64_value(text[text.size() - 3]) & 15) != 0) return false;
    return (text.size() / 4 * 3 - padding) >= 28;
}

// Solo se usa tras validar Base64 canonico y exclusivamente para la foto
// heredada. Decodificamos la cabecera, no la imagen completa.
static bool has_legacy_image_signature(const std::string& text) {
    static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned char bytes[12]{};
    uint32_t accumulator = 0;
    int bits = 0;
    size_t count = 0;
    for (char c : text) {
        if (c == '=') break;
        const auto v = alphabet.find(c);
        if (v == std::string::npos) return false;
        accumulator = (accumulator << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes[count++] = static_cast<unsigned char>((accumulator >> bits) & 0xff);
            if (count == sizeof(bytes)) break;
        }
    }
    const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    const bool is_png = count >= 8 && std::equal(std::begin(png), std::end(png), bytes);
    const bool is_jpeg = count >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8 && bytes[2] == 0xff;
    const bool is_gif = count >= 6 && (std::memcmp(bytes, "GIF87a", 6) == 0 || std::memcmp(bytes, "GIF89a", 6) == 0);
    const bool is_bmp = count >= 2 && bytes[0] == 'B' && bytes[1] == 'M';
    const bool is_webp = count >= 12 && std::memcmp(bytes, "RIFF", 4) == 0 && std::memcmp(bytes + 8, "WEBP", 4) == 0;
    return is_png || is_jpeg || is_gif || is_bmp || is_webp;
}

Encryption& Encryption::instance() {
    static Encryption enc;
    return enc;
}

// ============================================================================
// Base64 encode/decode
// ============================================================================
std::string Encryption::to_base64(const std::vector<unsigned char>& data) const {
#ifndef ALFRED_NO_OPENSSL
    BIO* bio = BIO_new(BIO_s_mem());
    BIO* b64 = BIO_new(BIO_f_base64());
    if (!bio || !b64) { BIO_free(bio); BIO_free(b64); throw std::runtime_error("Error creando codificador Base64"); }
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    bio = BIO_push(b64, bio);
    if (BIO_write(bio, data.data(), static_cast<int>(data.size())) != static_cast<int>(data.size()) || BIO_flush(bio) != 1) {
        BIO_free_all(bio); throw std::runtime_error("Error codificando Base64");
    }

    BUF_MEM* buf;
    BIO_get_mem_ptr(bio, &buf);
    std::string result(buf->data, buf->length);
    BIO_free_all(bio);
    return result;
#else
    // Fallback simple base64
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    uint32_t val = 0; int valb = -6;
    for (unsigned char c : data) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            result.push_back(table[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) result.push_back(table[((val << 8) >> (valb + 8)) & 0x3F]);
    while (result.size() % 4) result.push_back('=');
    return result;
#endif
}

std::vector<unsigned char> Encryption::from_base64(const std::string& encoded) const {
#ifndef ALFRED_NO_OPENSSL
    if (encoded.empty()) return {};
    BIO* bio = BIO_new_mem_buf(encoded.data(), static_cast<int>(encoded.size()));
    BIO* b64 = BIO_new(BIO_f_base64());
    if (!bio || !b64) { BIO_free(bio); BIO_free(b64); throw std::runtime_error("Error creando decodificador Base64"); }
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    bio = BIO_push(b64, bio);

    std::vector<unsigned char> result(encoded.size());
    int len = BIO_read(bio, result.data(), static_cast<int>(result.size()));
    BIO_free_all(bio);

    if (len > 0) result.resize(static_cast<size_t>(len));
    else result.clear();
    return result;
#else
    static const int lookup[] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,-1,0,1,2,3,4,5,6,7,8,9,
        10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,-1,26,27,
        28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51
    };
    std::vector<unsigned char> result;
    uint32_t val = 0; int valb = -8;
    for (char c : encoded) {
        if (c == '=' || c < 0 || static_cast<size_t>(c) >= sizeof(lookup) / sizeof(lookup[0])) break;
        int v = lookup[static_cast<int>(c)];
        if (v < 0) break;
        val = (val << 6) + v;
        valb += 6;
        if (valb >= 0) {
            result.push_back(static_cast<unsigned char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return result;
#endif
}

// ============================================================================
// Inicializacion y gestion de claves
// ============================================================================
bool Encryption::initialize(const std::string& key_path, bool key_required) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    key_path_ = key_path;
    initialized_ = true;
#ifdef ALFRED_NO_OPENSSL
    (void)key_required;
    key_status_ = "unsupported";
    return false;
#else
    std::error_code ec;
    const bool exists = std::filesystem::exists(key_path, ec);
    if (ec) { key_status_ = "invalid_key"; return false; }
    if (exists) {
        std::ifstream file(key_path, std::ios::binary);
        if (!file) { key_status_ = "invalid_key"; return false; }
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (file.bad()) { key_status_ = "invalid_key"; return false; }
        key_ = from_base64(content);
        if (key_.size() != 32 || to_base64(key_) != content) {
            key_.clear(); key_status_ = "invalid_key"; return false;
        }
        key_status_ = "ready";
        return true;
    }
    if (key_required) { key_status_ = "missing_key"; return false; }
    return generate_key_locked(key_path);
#endif
}

bool Encryption::generate_key_locked(const std::string& key_path) {
#ifdef ALFRED_NO_OPENSSL
    (void)key_path;
    return false;
#else
    key_.resize(32);
    if (RAND_bytes(key_.data(), 32) != 1) { key_.clear(); key_status_ = "missing_key"; return false; }
    key_path_ = key_path;
    if (!persist_key_locked()) { key_.clear(); key_status_ = "missing_key"; return false; }
    initialized_ = true;
    key_status_ = "ready";
    return true;
#endif
}

bool Encryption::persist_key_locked() const {
#ifdef ALFRED_NO_OPENSSL
    return false;
#else
    if (key_path_.empty() || key_.size() != 32) return false;
    const auto encoded = to_base64(key_);
    unsigned char random_bytes[16];
    if (RAND_bytes(random_bytes, sizeof(random_bytes)) != 1) return false;
    static const char digits[] = "0123456789abcdef";
    std::string suffix = ".tmp-";
    for (auto byte : random_bytes) { suffix += digits[byte >> 4]; suffix += digits[byte & 15]; }
    const std::filesystem::path target(key_path_);
    const auto temporary = std::filesystem::path(key_path_ + suffix);
#ifdef _WIN32
    HANDLE h = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(h, encoded.data(), static_cast<DWORD>(encoded.size()), &written, nullptr) &&
              written == encoded.size() && FlushFileBuffers(h);
    ok = CloseHandle(h) && ok;
    if (ok) ok = MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileW(temporary.c_str());
    return ok;
#else
    int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < encoded.size()) {
        const auto n = write(fd, encoded.data() + offset, encoded.size() - offset);
        if (n <= 0) break;
        offset += static_cast<size_t>(n);
    }
    bool ok = offset == encoded.size() && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (ok) ok = link(temporary.c_str(), target.c_str()) == 0;
    unlink(temporary.c_str());
    return ok;
#endif
#endif
}

bool Encryption::is_enabled() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return enabled_;
}
void Encryption::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    enabled_ = enabled;
}
bool Encryption::has_key() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return initialized_ && key_.size() == 32;
}
bool Encryption::is_supported() const {
#ifdef ALFRED_NO_OPENSSL
    return false;
#else
    return true;
#endif
}
std::string Encryption::status() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (key_status_ != "ready") return key_status_;
    return enabled_ ? "ready" : "disabled";
}
void Encryption::mark_key_invalid() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::fill(key_.begin(), key_.end(), 0);
    key_.clear();
    key_status_ = "invalid_key";
}

// ============================================================================
// AES-256-GCM encrypt/decrypt
// ============================================================================
std::vector<unsigned char> Encryption::aes_gcm_encrypt(
    const std::vector<unsigned char>& plaintext,
    const std::vector<unsigned char>& key) const {
#ifdef ALFRED_NO_OPENSSL
    (void)key;
    return plaintext;
#else
    // IV (12 bytes) + ciphertext + tag (16 bytes)
    std::vector<unsigned char> iv(12);
    if (RAND_bytes(iv.data(), 12) != 1) {
        log_error("Error generando IV aleatorio");
        return {};
    }

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return {};

    std::vector<unsigned char> result;
    result.insert(result.end(), iv.begin(), iv.end()); // Prepend IV

    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1
           && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1
           && EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), iv.data()) == 1;

    std::vector<unsigned char> ciphertext(plaintext.size() + 16);
    int len = 0;
    int ciphertext_len = 0;
    if (ok) {
        ok = EVP_EncryptUpdate(ctx, ciphertext.data(), &len,
                               plaintext.data(), static_cast<int>(plaintext.size())) == 1;
        ciphertext_len = len;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, ciphertext.data() + len, &len) == 1;
        ciphertext_len += len;
    }

    unsigned char tag[16];
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) {
        log_error("Error encriptando con AES-256-GCM");
        return {};
    }

    result.insert(result.end(), ciphertext.begin(),
                  ciphertext.begin() + ciphertext_len);
    result.insert(result.end(), tag, tag + 16);

    return result;
#endif
}

std::optional<std::vector<unsigned char>> Encryption::aes_gcm_decrypt(
    const std::vector<unsigned char>& ciphertext,
    const std::vector<unsigned char>& key) const {
#ifdef ALFRED_NO_OPENSSL
    (void)key;
    return ciphertext;
#else
    if (ciphertext.size() < 28) return std::nullopt; // IV(12) + min_data(0) + tag(16)

    // Extract IV, ciphertext, tag
    std::vector<unsigned char> iv(ciphertext.begin(), ciphertext.begin() + 12);
    std::vector<unsigned char> data(ciphertext.begin() + 12,
                                     ciphertext.end() - 16);
    std::vector<unsigned char> tag(ciphertext.end() - 16, ciphertext.end());

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;

    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1
           && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1
           && EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), iv.data()) == 1;

    std::vector<unsigned char> plaintext(data.size() + 16);
    int len = 0;
    int plaintext_len = 0;
    if (ok) {
        ok = EVP_DecryptUpdate(ctx, plaintext.data(), &len,
                               data.data(), static_cast<int>(data.size())) == 1;
        plaintext_len = len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16,
                                 const_cast<unsigned char*>(tag.data())) == 1;
    }

    int ret = ok ? EVP_DecryptFinal_ex(ctx, plaintext.data() + len, &len) : 0;
    EVP_CIPHER_CTX_free(ctx);

    if (ret <= 0) {
        return std::nullopt;
    }

    plaintext_len += len;
    plaintext.resize(static_cast<size_t>(plaintext_len));
    return plaintext;
#endif
}

// ============================================================================
// API publica de encrypt/decrypt
// ============================================================================
std::pair<std::string, int> Encryption::encode_record(const std::string& plaintext) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!enabled_) return {plaintext, 1};
    if (key_.size() != 32 || !is_supported()) throw std::runtime_error("Clave de cifrado no disponible");
    std::vector<unsigned char> data(plaintext.begin(), plaintext.end());
    auto encrypted = aes_gcm_encrypt(data, key_);
    if (encrypted.empty()) throw std::runtime_error("Fallo al cifrar datos");
    return {to_base64(encrypted), 2};
}
std::string Encryption::decode_record(const std::string& data, int format, bool legacy_profile_picture) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (format == 1) return data;
    if (format != 0 && format != 2) throw std::runtime_error("Formato de cifrado desconocido");
    const bool possible_envelope = looks_like_legacy_envelope(data);
    if (format == 0 && !possible_envelope) return data;
    const bool historical_picture = format == 0 && legacy_profile_picture && possible_envelope && has_legacy_image_signature(data);
    if (key_.size() != 32 || !is_supported()) {
        if (historical_picture) return data;
        throw std::runtime_error("Clave de descifrado no disponible");
    }
    if (!possible_envelope) throw std::runtime_error("Formato de datos cifrados invalido");
    auto encrypted = from_base64(data);
    auto plaintext = aes_gcm_decrypt(encrypted, key_);
    if (!plaintext) {
        if (format == 0) {
            if (historical_picture) return data;
            // Un registro legado con forma de AES-GCM podria ser ciphertext
            // corrupto o una clave incorrecta; nunca lo presentamos como texto.
            throw std::runtime_error("Registro legado ambiguo: no se pudo autenticar");
        }
        throw std::runtime_error("Fallo de autenticacion de datos cifrados");
    }
    return std::string(plaintext->begin(), plaintext->end());
}

} // namespace alfred
