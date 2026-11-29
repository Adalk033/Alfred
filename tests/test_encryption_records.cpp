#include "alfred/encryption.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

using alfred::Encryption;
namespace {
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void must_fail(F fn, const char* why) {
    bool failed = false;
    try { fn(); } catch (const std::exception&) { failed = true; }
    check(failed, why);
}
}

// Ejecutar cada modo como proceso independiente con un directorio temporal vacio.
int main(int argc, char** argv) {
    try {
        check(argc == 3, "uso: test_encryption_records <directorio> <modo>");
        const std::string mode = argv[2];
        const auto key = std::filesystem::path(argv[1]) / ("key-" + mode);
        const std::string picture = "iVBORw0KGgoAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
        auto& enc = Encryption::instance();
        if (mode == "invalid") {
            { std::ofstream f(key, std::ios::binary); f << "clave-invalida"; }
            check(!enc.initialize(key.string(), true), "clave invalida aceptada");
            std::ifstream f(key, std::ios::binary);
            std::string original((std::istreambuf_iterator<char>(f)), {});
            check(original == "clave-invalida", "clave invalida sobrescrita");
            enc.set_enabled(true);
            must_fail([&] { enc.encode_record("marcador-privado"); }, "escritura sin clave");
            check(enc.decode_record("texto sin cifrar", 0) == "texto sin cifrar", "texto legado sin clave");
            check(enc.decode_record(picture, 0, true) == picture, "foto antigua con clave invalida");
            must_fail([&] { enc.decode_record(picture, 0); }, "foto ambigua en otro campo");
            must_fail([&] { enc.decode_record(picture, 2, true); }, "foto marcada AES sin clave");
            must_fail([&] { enc.decode_record("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==", 0); }, "legado ambiguo sin clave");
        } else if (mode == "missing") {
            check(!enc.initialize(key.string(), true), "clave requerida generada");
            check(!std::filesystem::exists(key), "archivo de clave creado");
            enc.set_enabled(true);
            must_fail([&] { enc.encode_record("marcador-privado"); }, "escritura con clave ausente");
            check(enc.decode_record("texto sin cifrar", 0) == "texto sin cifrar", "texto legado con clave ausente");
            check(enc.decode_record(picture, 0, true) == picture, "foto antigua con clave ausente");
            must_fail([&] { enc.decode_record(picture, 0); }, "foto ambigua en otro campo");
            must_fail([&] { enc.decode_record(picture, 2, true); }, "foto marcada AES con clave ausente");
            must_fail([&] { enc.decode_record("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==", 0); }, "legado ambiguo con clave ausente");
        } else if (mode == "unsupported") {
            check(!enc.initialize(key.string()), "inicializacion sin OpenSSL aceptada");
            check(!enc.is_supported() && !enc.has_key() && enc.status() == "unsupported", "estado sin OpenSSL");
            check(!std::filesystem::exists(key), "clave creada sin OpenSSL");
            check(enc.decode_record("texto marcado", 1) == "texto marcado", "texto marcado sin OpenSSL");
            check(enc.decode_record("texto antiguo sin cifrar", 0) == "texto antiguo sin cifrar", "texto legado sin OpenSSL");
            check(enc.decode_record(picture, 0, true) == picture, "foto antigua sin OpenSSL");
            must_fail([&] { enc.decode_record(picture, 0); }, "foto ambigua en otro campo sin OpenSSL");
            must_fail([&] { enc.decode_record(picture, 2, true); }, "foto marcada AES sin OpenSSL");
            must_fail([&] { enc.decode_record("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==", 0); }, "legado ambiguo sin OpenSSL");
            must_fail([&] { enc.decode_record("texto", 2); }, "AES aceptado sin OpenSSL");
            enc.set_enabled(true);
            must_fail([&] { enc.encode_record("marcador-privado"); }, "cifrado activo sin OpenSSL");
        } else if (mode == "roundtrip") {
            check(enc.initialize(key.string()), "no se pudo crear clave");
            enc.set_enabled(true);
            for (const std::string input : {std::string(), std::string("texto sensible \xc3\xb1")}) {
                auto first = enc.encode_record(input), second = enc.encode_record(input);
                check(first.second == 2 && first.first != second.first, "formato o nonce");
                check(enc.decode_record(first.first, 2) == input, "roundtrip AES");
                auto tampered = first.first;
                tampered[0] = tampered[0] == 'A' ? 'B' : 'A';
                must_fail([&] { enc.decode_record(tampered, 2); }, "autenticacion alterada");
                must_fail([&] { enc.decode_record(first.first.substr(0, 8), 2); }, "cifrado truncado");
            }
            check(enc.decode_record("texto antiguo", 0) == "texto antiguo", "texto legado");
            check(enc.decode_record(picture, 0, true) == picture, "foto antigua con clave valida");
            must_fail([&] { enc.decode_record(picture, 0); }, "foto ambigua con clave valida");
            must_fail([&] { enc.decode_record(picture, 2, true); }, "foto marcada AES adulterada");
            check(enc.decode_record("texto marcado", 1) == "texto marcado", "texto marcado");
            must_fail([&] { enc.decode_record("dato", 99); }, "formato desconocido");
        } else throw std::runtime_error("modo desconocido");
        std::cout << "OK " << mode << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
