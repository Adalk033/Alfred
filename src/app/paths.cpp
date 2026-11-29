// ============================================================================
// paths.cpp - Resolucion de rutas del sistema
// ============================================================================
#include "alfred/paths.h"
#include "alfred/config.h"
#include <cstdlib>
#include <vector>
#include <stdexcept>

#ifdef _WIN32
#include <shlobj.h>
#include <windows.h>
#pragma comment(lib, "shell32.lib")
#endif

namespace alfred {

fs::path get_app_data_dir() {
#ifdef _WIN32
    SetLastError(ERROR_SUCCESS);
    const DWORD size = GetEnvironmentVariableW(L"ALFRED_DATA_DIR", nullptr, 0);
    if (size > 0) {
        std::vector<wchar_t> value(size);
        const DWORD written = GetEnvironmentVariableW(L"ALFRED_DATA_DIR", value.data(), size);
        if (written == 0 || written >= size) throw std::runtime_error("ALFRED_DATA_DIR invalido");
        fs::path override_path(value.data());
        if (!override_path.is_absolute()) throw std::runtime_error("ALFRED_DATA_DIR debe ser absoluto");
        return override_path.lexically_normal();
    }
    if (GetLastError() != ERROR_ENVVAR_NOT_FOUND)
        throw std::runtime_error("ALFRED_DATA_DIR vacio o inaccesible");
#else
    if (const char* value = std::getenv("ALFRED_DATA_DIR")) {
        fs::path override_path(value);
        if (override_path.empty() || !override_path.is_absolute())
            throw std::runtime_error("ALFRED_DATA_DIR debe ser absoluto");
        return override_path.lexically_normal();
    }
#endif
#ifdef _WIN32
    // Windows: %APPDATA%/Alfred/
    wchar_t* appdata = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata) == S_OK) {
        fs::path result = fs::path(appdata) / "Alfred";
        CoTaskMemFree(appdata);
        return result;
    }
    // Fallback Unicode si Known Folders no estuviera disponible.
    DWORD env_len = GetEnvironmentVariableW(L"APPDATA", nullptr, 0);
    if (env_len > 0) {
        std::vector<wchar_t> env(env_len);
        if (GetEnvironmentVariableW(L"APPDATA", env.data(), env_len) > 0) {
            return fs::path(env.data()) / "Alfred";
        }
    }
    return fs::path("./data");
#elif defined(__APPLE__)
    // macOS: ~/Library/Application Support/Alfred/
    const char* home = std::getenv("HOME");
    if (home) return fs::path(home) / "Library" / "Application Support" / "Alfred";
    return fs::path("./data");
#else
    // Linux: ~/.alfred/
    const char* home = std::getenv("HOME");
    if (home) return fs::path(home) / ".alfred";
    return fs::path("./data");
#endif
}

fs::path get_db_path() {
    return get_app_data_dir() / "db" / "alfred.db";
}

fs::path get_models_dir() {
    return get_app_data_dir() / "models";
}

fs::path get_docs_dir() {
    return get_app_data_dir() / "documents";
}

fs::path get_logs_dir() {
    return get_app_data_dir() / "logs";
}

fs::path get_encryption_key_path() {
    return get_app_data_dir() / "data" / "secret.key";
}

void init_paths() {
    // Crear todos los directorios necesarios
    const std::vector<fs::path> dirs = {
        get_app_data_dir(),
        get_db_path().parent_path(),
        get_models_dir(),
        get_docs_dir(),
        get_logs_dir(),
        get_encryption_key_path().parent_path(),
    };

    for (const auto& dir : dirs) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec || !fs::is_directory(dir))
            throw std::runtime_error("No se pudo crear el directorio de datos de Alfred");
    }

    // Actualizar config global con rutas resueltas
    auto& cfg = get_config();
    cfg.data_dir   = get_app_data_dir().string();
    cfg.db_path    = get_db_path().string();
    cfg.models_dir = get_models_dir().string();
    cfg.docs_dir   = get_docs_dir().string();
    cfg.logs_dir   = get_logs_dir().string();
}

} // namespace alfred
