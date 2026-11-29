// ============================================================================
// main.cpp - Punto de entrada de Alfred (Asistente IA local)
// ============================================================================
// Servidor REST HTTP con llama.cpp + CUDA
// Sin dependencia de Ollama - inferencia directa con modelos GGUF
//
// Para compilar y ejecutar:
//   cmake -S . -B build -DALFRED_CUDA=ON
//   cmake --build build --config Release
//   ./build/Release/alfred.exe
//
// Modelos requeridos en %APPDATA%/Alfred/models/ (o ~/.alfred/models/):
//   - gemma-2-9b-it-Q5_K_M.gguf  (LLM)
// ============================================================================

#include "alfred/config.h"
#include "alfred/paths.h"
#include "alfred/logger.h"
#include "alfred/gpu_manager.h"
#include "alfred/db_manager.h"
#include "alfred/database_backup.h"
#include "alfred/encryption.h"
#include "alfred/alfred_core.h"
#include "alfred/http_server.h"
#include "alfred/pdf_extractor.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <csignal>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace {

class ProfileLock {
public:
    ProfileLock(const std::filesystem::path& file, bool exclusive) {
#ifdef _WIN32
        handle_ = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) throw std::runtime_error("No se pudo abrir el bloqueo del perfil");
        OVERLAPPED range{};
        const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
        if (!LockFileEx(handle_, flags, 0, 1, 0, &range)) {
            CloseHandle(handle_);
            throw std::runtime_error("El perfil esta ocupado o no se pudo bloquear");
        }
#else
        fd_ = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ < 0) throw std::runtime_error("No se pudo abrir el bloqueo del perfil");
        if (flock(fd_, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
            close(fd_);
            throw std::runtime_error("El perfil esta ocupado o no se pudo bloquear");
        }
#endif
    }

    ProfileLock(const ProfileLock&) = delete;
    ProfileLock& operator=(const ProfileLock&) = delete;

    ~ProfileLock() {
#ifdef _WIN32
        CloseHandle(handle_);
#else
        close(fd_);
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

enum class Maintenance { none, backup, restore };

} // namespace

// Servidor global para manejo de senales
static std::unique_ptr<alfred::HttpServer> g_server;
// Flag async-signal-safe: el handler solo lo setea; el hilo principal
// hace el stop() real (que toma mutexes y loguea, no seguro en un handler).
static volatile std::sig_atomic_t g_stop_requested = 0;

void signal_handler(int /*signum*/) {
    g_stop_requested = 1;
}

void print_banner() {
    std::cout << "\n";
    std::cout << "  ================================================================\n";
    std::cout << "  Alfred - Asistente IA Local\n";
    std::cout << "  ================================================================\n";
    std::cout << "  Motor:     llama.cpp + GGUF (HuggingFace)\n";
    std::cout << "  Backend:   C++ nativo con cpp-httplib\n";
    std::cout << "  Database:  SQLite (encriptacion AES-256-GCM)\n";
    std::cout << "  ================================================================\n";
    std::cout << "\n";
}

int main(int argc, char* argv[]) {
    // Parsear argumentos CLI
    std::string host = "127.0.0.1";
    int port = 8000;
    bool verbose = false;
    Maintenance maintenance = Maintenance::none;
    std::filesystem::path maintenance_file;
    bool confirm_restore = false;

    std::string auth_token;

    auto print_help = []() {
        std::cout << "Uso: alfred [opciones]\n";
        std::cout << "  --host <addr>        Direccion de escucha (default: 127.0.0.1)\n";
        std::cout << "  --port, -p <port>    Puerto (default: 8000)\n";
        std::cout << "  --auth-token <hex>   Token requerido en la cabecera X-Alfred-Token\n";
        std::cout << "  --verbose, -v        Modo verboso\n";
        std::cout << "  --backup-db <file>   Guardar copia SQLite del perfil\n";
        std::cout << "  --restore-db <file> --confirm-restore   Restaurar con Alfred cerrado\n";
        std::cout << "  --help, -h           Mostrar ayuda\n";
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--backup-db" || arg == "--restore-db") {
            if (maintenance != Maintenance::none || i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("--")) {
                std::cerr << "[ERROR] Especifica una operacion de base de datos y su archivo.\n";
                return 1;
            }
            maintenance = arg == "--backup-db" ? Maintenance::backup : Maintenance::restore;
            maintenance_file = argv[++i];
        } else if (arg == "--confirm-restore") {
            confirm_restore = true;
        } else if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            try {
                port = std::stoi(argv[++i]);
            } catch (const std::exception&) {
                std::cerr << "[ERROR] Puerto invalido: " << argv[i] << "\n";
                return 1;
            }
        } else if (arg == "--auth-token" && i + 1 < argc) {
            auth_token = argv[++i];
        } else if (arg == "--verbose" || arg == "-v") {
            verbose = true;
        } else if (arg == "--help" || arg == "-h") {
            print_help();
            return 0;
        }
    }

    if (confirm_restore != (maintenance == Maintenance::restore)) {
        std::cerr << "[ERROR] La restauracion requiere --restore-db <file> --confirm-restore.\n";
        return 1;
    }

    if (maintenance == Maintenance::none) print_banner();

    // 1. Inicializar rutas
    if (maintenance == Maintenance::none) std::cout << "[1/5] Inicializando rutas...\n";
    std::unique_ptr<ProfileLock> profile_lock;
    try {
        alfred::init_paths();
        const auto database = alfred::get_db_path();
        profile_lock = std::make_unique<ProfileLock>(database.parent_path() / "profile.lock",
                                                     maintenance == Maintenance::restore);
        if (maintenance == Maintenance::backup) {
            alfred::backup_profile_database(database, maintenance_file);
            std::cout << "Copia SQLite guardada.\n";
            return 0;
        }
        if (maintenance == Maintenance::restore) {
            alfred::restore_profile_database(maintenance_file, database, alfred::get_encryption_key_path());
            std::cout << "Base de datos restaurada.\n";
            return 0;
        }
    } catch (const std::exception& error) {
        std::cerr << "[ERROR] " << error.what() << "\n";
        return 1;
    }
    auto& cfg = alfred::get_config();

    // El CLI es la unica fuente de verdad para host/port: sincronizar con la
    // config global para que el resto de la app consulte un solo lugar.
    cfg.host = host;
    cfg.port = port;

    // 2. Inicializar logger
    std::cout << "[2/5] Inicializando logger...\n";
    alfred::init_logger(cfg.logs_dir, verbose ? "debug" : "info");
    alfred::log_info("Alfred iniciando...");

    // 3. Registrar handler de senales
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // 4. Inicializar base de datos
    std::cout << "[3/5] Inicializando base de datos...\n";
    alfred::DBManager::instance().initialize(cfg.db_path);
    alfred::log_info("Base de datos inicializada");

    // 5. Configurar encriptacion: cargar/generar la clave persistente y
    // restaurar el estado habilitado/deshabilitado guardado en la DB.
    std::cout << "[4/5] Configurando encriptacion...\n";
    auto& encryption = alfred::Encryption::instance();
    auto enc_enabled = alfred::DBManager::instance().get_app_setting("encryption_enabled");
    const bool enabled = enc_enabled && *enc_enabled == "1";
    encryption.initialize(alfred::get_encryption_key_path().string(),
                          alfred::DBManager::instance().encryption_key_required());
    alfred::DBManager::instance().validate_encryption_key();
    // La intencion persistida se respeta incluso si falta la clave o OpenSSL.
    encryption.set_enabled(enabled);
    alfred::log_info("Estado de cifrado: " + encryption.status());

    // 5.5 Inicializar PDFium (extraccion de PDFs)
    alfred::PdfExtractor::initialize();

    // 6. Inicializar Alfred Core (carga modelos)
    std::cout << "[5/5] Inicializando Alfred Core (cargando modelos)...\n";
    alfred::AlfredCore core;
    if (!core.initialize()) {
        alfred::log_error("Error inicializando Alfred Core");
        std::cerr << "[ERROR] No se pudo inicializar Alfred Core.\n";
        std::cerr << "Verifica que los modelos GGUF esten en: " << cfg.models_dir << "\n";
        // Continuar de todas formas - API estara disponible pero sin LLM
    }

    // 7. Configurar y arrancar servidor HTTP
    std::cout << "\n  Iniciando servidor HTTP...\n";
    g_server = std::make_unique<alfred::HttpServer>();
    // Debe fijarse antes de setup(): el token queda capturado por el
    // pre-routing handler. Vacio si no se paso --auth-token (arranque manual).
    g_server->set_auth_token(auth_token);
    if (!auth_token.empty()) {
        alfred::log_info("Autenticacion por token habilitada");
    }

    if (!g_server->setup(core)) {
        alfred::log_error("Error configurando servidor HTTP");
        return 1;
    }

    // Reservar el puerto antes de anunciar que esta listo: si esta en uso,
    // el error se reporta aqui y no despues de un falso "OK".
    if (!g_server->bind(cfg.host, cfg.port)) {
        std::cerr << "\n  [ERROR] No se pudo iniciar en http://" << cfg.host
                  << ":" << cfg.port << " (¿puerto en uso?)\n";
        return 1;
    }

    alfred::log_info("Servidor listo en http://" + cfg.host + ":" + std::to_string(cfg.port));
    std::cout << "\n  [OK] Alfred listo en http://" << cfg.host << ":" << cfg.port << "\n";
    std::cout << "  [OK] API docs: GET /health, POST /query, GET /models\n";
    std::cout << "  [OK] Presiona Ctrl+C para detener\n\n";

    // El handler de senal solo toca sig_atomic_t. Este hilo auxiliar ejecuta
    // stop(), que usa locks y logging y por tanto no es async-signal-safe.
    std::thread signal_monitor([] {
        while (!g_stop_requested) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (g_server) g_server->stop();
    });

    // Bloqueante - corre hasta Ctrl+C
    g_server->start();
    g_stop_requested = 1;
    if (signal_monitor.joinable()) signal_monitor.join();

    // Limpieza
    alfred::log_info("Alfred detenido correctamente");
    std::cout << "[Alfred] Hasta la vista.\n";

    return 0;
}
