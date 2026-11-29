// ============================================================================
// encryption.h - Encriptacion AES-256-GCM
// ============================================================================
// Equivalente a: OldProject/backend/utils/security.py (parte de encriptacion)
// Reemplaza Fernet de Python con AES-256-GCM via OpenSSL.
// Sin OpenSSL, se rechazan las operaciones que requieren cifrado.
// ============================================================================
#pragma once

#include <string>
#include <optional>
#include <vector>
#include <mutex>
#include <utility>

namespace alfred {

class Encryption {
public:
    static Encryption& instance();

    // Inicializar encriptacion con clave existente o generar nueva
    bool initialize(const std::string& key_path, bool key_required = false);

    // Estado
    bool is_enabled() const;
    void set_enabled(bool enabled);
    bool has_key() const;
    bool is_supported() const;
    std::string status() const;
    std::pair<std::string, int> encode_record(const std::string& data) const;
    std::string decode_record(const std::string& data, int format, bool legacy_profile_picture = false) const;

    void mark_key_invalid();

private:
    Encryption() = default;

    // Protege key_/enabled_/initialized_/key_path_: los handlers HTTP mutan
    // el estado mientras los threads de DB encriptan/desencriptan.
    mutable std::mutex state_mutex_;

    std::vector<unsigned char> key_;
    std::string key_path_;
    // La encriptacion solo se activa explicitamente (POST /encryption/setup)
    // y el estado persiste en app_settings ("encryption_enabled").
    bool enabled_ = false;
    bool initialized_ = false;
    std::string key_status_ = "missing_key";

    // Helpers internos (se llaman con state_mutex_ ya tomado)
    bool generate_key_locked(const std::string& key_path);
    bool persist_key_locked() const;
    std::vector<unsigned char> aes_gcm_encrypt(const std::vector<unsigned char>& plaintext,
                                               const std::vector<unsigned char>& key) const;
    std::optional<std::vector<unsigned char>> aes_gcm_decrypt(const std::vector<unsigned char>& ciphertext,
                                               const std::vector<unsigned char>& key) const;
    std::string to_base64(const std::vector<unsigned char>& data) const;
    std::vector<unsigned char> from_base64(const std::string& encoded) const;
};

} // namespace alfred
