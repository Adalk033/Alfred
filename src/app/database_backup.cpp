#include "alfred/database_backup.h"
#include "alfred/encryption.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <SQLiteCpp/Backup.h>
#include <sqlite3.h>

#include <array>
#include <chrono>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace alfred {
namespace {

// Crea un directorio temporal hermano con creacion atomica: no se abre ni se
// reemplaza un archivo existente aportado por otro proceso.
class StagingFile {
public:
    explicit StagingFile(const fs::path& final_path) {
        const auto parent = final_path.parent_path();
        if (parent.empty() || !fs::is_directory(parent))
            throw std::runtime_error("El directorio de respaldo no existe");
        std::random_device random;
        for (int i = 0; i < 32; ++i) {
            directory_ = parent / (".alfred-backup-" + std::to_string(random()) + "-" + std::to_string(random()));
            std::error_code ec;
            if (fs::create_directory(directory_, ec)) {
                file_ = directory_ / "snapshot.sqlite";
                return;
            }
            if (ec && ec != std::errc::file_exists)
                throw std::runtime_error("No se pudo crear directorio temporal de respaldo");
        }
        throw std::runtime_error("No se pudo reservar archivo temporal de respaldo");
    }
    ~StagingFile() {
        std::error_code ignored;
        fs::remove(file_, ignored);
        auto journal = file_; journal += "-journal";
        auto wal = file_; wal += "-wal";
        auto shm = file_; shm += "-shm";
        fs::remove(journal, ignored);
        fs::remove(wal, ignored);
        fs::remove(shm, ignored);
        fs::remove(directory_, ignored);
    }
    const fs::path& path() const { return file_; }
    void publish(const fs::path& destination) {
        // El staging comparte volumen con destino. Ninguna variante reemplaza
        // un archivo existente, incluso si se crea despues de la validacion.
#ifdef _WIN32
        if (!MoveFileExW(file_.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("No se pudo publicar el respaldo sin sobrescribir un archivo existente");
#else
        std::error_code ec;
        fs::create_hard_link(file_, destination, ec);
        if (ec) throw std::runtime_error("No se pudo publicar el respaldo sin sobrescribir un archivo existente");
#endif
    }
private:
    fs::path directory_;
    fs::path file_;
};

void copy_database(SQLite::Database& source, SQLite::Database& destination) {
    SQLite::Backup backup(destination, source);
    // Un bloqueo temporal no debe hacer esperar indefinidamente al comando.
    for (int retry = 0; retry < 100; ++retry) {
        const int result = backup.executeStep(-1);
        if (result == SQLITE_DONE) return;
        if (result != SQLITE_OK && result != SQLITE_BUSY && result != SQLITE_LOCKED)
            throw std::runtime_error("No se pudo copiar la base de datos");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    throw std::runtime_error("Tiempo agotado esperando acceso a la base de datos");
}

void check_integrity(SQLite::Database& db) {
    SQLite::Statement q(db, "PRAGMA integrity_check");
    if (!q.executeStep() || q.getColumn(0).getString() != "ok" || q.executeStep())
        throw std::runtime_error("La integridad de la base de datos no es valida");
}

void require_columns(SQLite::Database& db, const std::string& table,
                     std::initializer_list<const char*> required) {
    // Los nombres de tabla son constantes internas, nunca argumentos del usuario.
    SQLite::Statement table_query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
    table_query.bind(1, table);
    if (!table_query.executeStep()) throw std::runtime_error("Esquema de respaldo incompatible");
    SQLite::Statement q(db, "PRAGMA table_info(" + table + ")");
    std::unordered_set<std::string> names;
    while (q.executeStep()) names.insert(q.getColumn(1).getString());
    for (const auto* name : required)
        if (names.count(name) == 0) throw std::runtime_error("Esquema de respaldo incompatible");
}

void validate_restore(SQLite::Database& db, const fs::path& key_path) {
    check_integrity(db);
    SQLite::Statement version_query(db, "PRAGMA user_version");
    if (!version_query.executeStep()) throw std::runtime_error("No se pudo leer la version del respaldo");
    const int version = version_query.getColumn(0).getInt();
    if (version < 2 || version > 3) throw std::runtime_error("Version de respaldo no compatible");
    require_columns(db, "conversation_threads", {"id", "title", "created_at", "updated_at", "metadata", "revision"});
    require_columns(db, "conversation_messages", {"id", "conversation_id", "role", "content", "timestamp", "metadata", "content_format"});
    require_columns(db, "memory", {"key", "value", "value_format"});
    require_columns(db, "user_settings", {"key", "value", "value_format"});
    require_columns(db, "model_settings", {"key", "value"});
    require_columns(db, "app_settings", {"key", "value"});
    require_columns(db, "document_paths", {"id", "path", "enabled", "documents_count", "added_at"});
    require_columns(db, "documents_meta", {"id", "file_path", "file_hash", "chunk_count", "status", "indexed_at"});
    if (version == 3) require_columns(db, "conversation_messages", {"attachment_names", "attachment_names_format"});

    // La restauracion nunca genera ni sustituye la clave. Un respaldo
    // completamente en claro puede validarse sin clave ni OpenSSL.
    auto& encryption = Encryption::instance();
    std::error_code key_ec;
    const bool key_exists = !key_path.empty() && fs::is_regular_file(key_path, key_ec);
    if (key_ec && key_ec != std::errc::no_such_file_or_directory)
        throw std::runtime_error("No se pudo comprobar la clave de cifrado");
    const bool key_valid = key_exists && encryption.initialize(key_path.string(), true) && encryption.has_key();
    if (!key_valid) encryption.mark_key_invalid();
    std::string query = "SELECT content, content_format, 0 FROM conversation_messages "
                        "UNION ALL SELECT value, value_format, 0 FROM memory "
                        "UNION ALL SELECT value, value_format, key='profile_picture' FROM user_settings "
                        "WHERE key IN ('user_name','user_age','profile_picture')";
    if (version == 3)
        query += " UNION ALL SELECT attachment_names, attachment_names_format, 0 FROM conversation_messages";
    SQLite::Statement values(db, query);
    while (values.executeStep()) {
        const int format = values.getColumn(1).getInt();
        if (format != 0 && format != 1 && format != 2) throw std::runtime_error("Formato de cifrado no compatible");
        if (format == 0) {
            // decode_record deja pasar texto inequívoco y rechaza posibles
            // envelopes que no puedan autenticarse con la clave disponible.
            encryption.decode_record(values.getColumn(0).getString(), 0, values.getColumn(2).getInt() != 0);
        }
        if (format == 2) {
            if (!key_valid) throw std::runtime_error("Se requiere la clave original de cifrado");
            encryption.decode_record(values.getColumn(0).getString(), 2);
        }
    }
    SQLite::Statement setting(db, "SELECT value FROM app_settings WHERE key='encryption_enabled'");
    if (setting.executeStep() && setting.getColumn(0).getString() == "1" && !key_valid)
        throw std::runtime_error("Se requiere la clave original de cifrado");
    // Si no hay registro autenticable, no es posible demostrar que una clave
    // estructuralmente valida corresponda al respaldo.
}

void require_distinct(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const auto canonical_a = fs::weakly_canonical(a, ec);
    if (ec) throw std::runtime_error("No se pudo resolver la ruta de origen");
    const auto canonical_b = fs::weakly_canonical(b, ec);
    if (ec) throw std::runtime_error("No se pudo resolver la ruta de destino");
    if (canonical_a == canonical_b) throw std::runtime_error("Origen y destino deben ser distintos");
    if (fs::exists(a, ec) && !ec && fs::exists(b, ec) && !ec && fs::equivalent(a, b, ec))
        throw std::runtime_error("Origen y destino identifican el mismo archivo");
    if (ec) throw std::runtime_error("No se pudo comprobar las rutas");
}

} // namespace

void backup_profile_database(const fs::path& source, const fs::path& backup) {
    const auto source_path = fs::absolute(source);
    const auto backup_path = fs::absolute(backup);
    require_distinct(source_path, backup_path);
    if (!fs::is_regular_file(source_path)) throw std::runtime_error("Base de datos de origen no encontrada");
    StagingFile staging(backup_path);
    {
        SQLite::Database source_db(source_path, SQLite::OPEN_READONLY);
        SQLite::Database staged_db(staging.path(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        copy_database(source_db, staged_db);
        check_integrity(staged_db);
    }
    staging.publish(backup_path);
}

void restore_profile_database(const fs::path& backup, const fs::path& destination,
                              const fs::path& key_path) {
    const auto backup_path = fs::absolute(backup);
    const auto destination_path = fs::absolute(destination);
    const auto key_absolute = key_path.empty() ? fs::path{} : fs::absolute(key_path);
    require_distinct(backup_path, destination_path);
    if (!key_absolute.empty()) {
        require_distinct(backup_path, key_absolute);
        require_distinct(destination_path, key_absolute);
    }
    if (!fs::is_regular_file(backup_path)) throw std::runtime_error("Respaldo no encontrado");
    SQLite::Database source(backup_path, SQLite::OPEN_READONLY);
    // Fijar la misma instantanea de origen desde la validacion hasta la copia.
    SQLite::Transaction source_snapshot(source);
    validate_restore(source, key_absolute);

    if (!fs::is_directory(destination_path.parent_path()))
        throw std::runtime_error("Directorio de destino inexistente");
    if (fs::exists(destination_path)) {
        if (!fs::is_regular_file(destination_path)) throw std::runtime_error("Destino de restauracion invalido");
        fs::path recovery;
        for (int i = 1; i <= 10000; ++i) {
            recovery = destination_path;
            recovery += ".before-restore." + std::to_string(i) + ".sqlite";
            std::error_code ec;
            if (!fs::exists(recovery, ec) && !ec) break;
            if (ec || i == 10000) throw std::runtime_error("No hay nombre libre para copia de recuperacion");
        }
        require_distinct(backup_path, recovery);
        if (!key_absolute.empty()) require_distinct(key_absolute, recovery);
        backup_profile_database(destination_path, recovery);
        SQLite::Database dest(destination_path, SQLite::OPEN_READWRITE);
        copy_database(source, dest);
    } else {
        // Un fallo o interrupcion anterior a la publicacion no crea un
        // destino vacio; si otro proceso lo crea, publish falla sin reemplazarlo.
        StagingFile staging(destination_path);
        {
            SQLite::Database staged_db(staging.path(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
            copy_database(source, staged_db);
            check_integrity(staged_db);
        }
        staging.publish(destination_path);
    }
}
} // namespace alfred
