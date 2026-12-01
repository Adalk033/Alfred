// ============================================================================
// db_manager.cpp - Gestor de base de datos SQLite
// ============================================================================
#include "alfred/db_manager.h"
#include "alfred/encryption.h"
#include "alfred/string_utils.h"
#include "alfred/logger.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <unordered_set>
#include <memory>
#include <stdexcept>
#include <limits>
#include <array>
#include <tuple>

namespace alfred {

// Campos sensibles de usuario que se encriptan
const std::unordered_set<std::string> DBManager::SENSITIVE_USER_SETTINGS = {
    "user_name", "user_age", "profile_picture"
};

// Instancia global de la base de datos
static std::unique_ptr<SQLite::Database> g_db;

static std::string current_timestamp() {
    auto now = std::chrono::system_clock::now();
    auto time = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &time);
#else
    localtime_r(&time, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

DBManager& DBManager::instance() {
    static DBManager mgr;
    return mgr;
}

void DBManager::initialize(const std::string& db_path) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (initialized_) return;
    db_path_ = db_path;

    log_info("Inicializando base de datos: " + db_path);

    try {
        g_db = std::make_unique<SQLite::Database>(
            db_path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);

        g_db->exec("PRAGMA foreign_keys=ON");
        g_db->exec("PRAGMA busy_timeout=5000");

        // user_version es un entero de esquema propio de Alfred: 0 es legado,
        // 1 incorpora las migraciones historicas y la revision de mensajes.
        SQLite::Transaction migration(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
        int version = 0;
        {
            SQLite::Statement q(*g_db, "PRAGMA user_version");
            if (!q.executeStep()) throw std::runtime_error("No se pudo leer user_version");
            version = q.getColumn(0).getInt();
        }
        if (version > 3 || version < 0)
            throw std::runtime_error("Version de base de datos incompatible");
        if (version == 0) {
            // Recuperar las tablas temporales ANTES de CREATE TABLE IF NOT EXISTS,
            // para no crear una tabla vacia al lado de la unica copia de los datos.
            run_migrations();
            create_tables();
            g_db->exec("PRAGMA user_version=1");
            version = 1;
        }
        if (version == 1) {
            g_db->exec("ALTER TABLE conversation_messages ADD COLUMN content_format INTEGER NOT NULL DEFAULT 0");
            g_db->exec("ALTER TABLE memory ADD COLUMN value_format INTEGER NOT NULL DEFAULT 0");
            g_db->exec("ALTER TABLE user_settings ADD COLUMN value_format INTEGER NOT NULL DEFAULT 0");
            // Una instalacion que nunca configuro el cifrado solo tiene texto.
            g_db->exec("UPDATE conversation_messages SET content_format=1 WHERE NOT EXISTS (SELECT 1 FROM app_settings WHERE key='encryption_enabled')");
            g_db->exec("UPDATE memory SET value_format=1 WHERE NOT EXISTS (SELECT 1 FROM app_settings WHERE key='encryption_enabled')");
            g_db->exec("UPDATE user_settings SET value_format=1 WHERE NOT EXISTS (SELECT 1 FROM app_settings WHERE key='encryption_enabled')");
            g_db->exec("PRAGMA user_version=2");
            version = 2;
        }
        if (version == 2) {
            g_db->exec("ALTER TABLE conversation_messages ADD COLUMN attachment_names TEXT NOT NULL DEFAULT '[]'");
            g_db->exec("ALTER TABLE conversation_messages ADD COLUMN attachment_names_format INTEGER NOT NULL DEFAULT 1");
            g_db->exec("PRAGMA user_version=3");
        }
        g_db->exec(R"(
            CREATE TABLE IF NOT EXISTS conversation_agent_transcripts (
                message_id INTEGER PRIMARY KEY REFERENCES conversation_messages(id) ON DELETE CASCADE,
                content TEXT NOT NULL,
                content_format INTEGER NOT NULL
            )
        )");
        migration.commit();
        // WAL modifica persistentemente la base; activarlo solo despues del commit.
        g_db->exec("PRAGMA journal_mode=WAL");

        initialized_ = true;
        log_info("Base de datos inicializada correctamente");
    } catch (const SQLite::Exception& e) {
        log_error("Error inicializando DB: " + std::string(e.what()));
        throw;
    }
}

bool DBManager::encryption_key_required() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement q(*g_db, R"(
        SELECT EXISTS(SELECT 1 FROM conversation_messages WHERE content_format IN (0,2))
            OR EXISTS(SELECT 1 FROM conversation_messages WHERE attachment_names_format=2)
            OR EXISTS(SELECT 1 FROM conversation_agent_transcripts WHERE content_format=2)
            OR EXISTS(SELECT 1 FROM memory WHERE value_format IN (0,2))
            OR EXISTS(SELECT 1 FROM user_settings WHERE key IN ('user_name','user_age','profile_picture') AND value_format IN (0,2))
            OR EXISTS(SELECT 1 FROM app_settings WHERE key='encryption_enabled' AND value='1')
    )");
    return q.executeStep() && q.getColumn(0).getInt() != 0;
}

void DBManager::validate_encryption_key() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    if (!enc.has_key() || !enc.is_supported()) return;
    SQLite::Statement q(*g_db, R"(
        SELECT content FROM conversation_messages WHERE content_format=2
        UNION ALL SELECT attachment_names FROM conversation_messages WHERE attachment_names_format=2
        UNION ALL SELECT content FROM conversation_agent_transcripts WHERE content_format=2
        UNION ALL SELECT value FROM memory WHERE value_format=2
        UNION ALL SELECT value FROM user_settings WHERE value_format=2
    )");
    bool found = false;
    while (q.executeStep()) {
        found = true;
        try {
            enc.decode_record(q.getColumn(0).getString(), 2);
            return;
        } catch (const std::runtime_error&) {
            // Otra fila puede estar intacta aunque esta este corrupta.
        }
    }
    if (found) enc.mark_key_invalid();
}

void DBManager::set_encryption_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
    auto& enc = Encryption::instance();
    if (enabled && (!enc.is_supported() || !enc.has_key()))
        throw std::runtime_error("Clave de cifrado no disponible");
    SQLite::Statement q(*g_db, "INSERT OR REPLACE INTO app_settings (key, value) VALUES ('encryption_enabled', ?)");
    q.bind(1, enabled ? "1" : "0");
    q.exec();
    tx.commit();
    enc.set_enabled(enabled);
}

void DBManager::create_tables() {
    // Hilos de conversacion
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS conversation_threads (
            id TEXT PRIMARY KEY,
            title TEXT DEFAULT '',
            created_at TEXT NOT NULL,
            updated_at TEXT NOT NULL,
            metadata TEXT DEFAULT '{}',
            revision INTEGER NOT NULL DEFAULT 0
        )
    )");

    // Mensajes de conversacion
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS conversation_messages (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            conversation_id TEXT NOT NULL,
            role TEXT NOT NULL,
            content TEXT NOT NULL,
            timestamp TEXT NOT NULL,
            metadata TEXT DEFAULT '{}',
            FOREIGN KEY (conversation_id) REFERENCES conversation_threads(id) ON DELETE CASCADE
        )
    )");

    // Memoria key-value
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS memory (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL
        )
    )");

    // Configuracion de usuario
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS user_settings (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL
        )
    )");

    // Configuracion de modelos
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS model_settings (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL
        )
    )");

    // Rutas de documentos
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS document_paths (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            path TEXT NOT NULL UNIQUE,
            enabled INTEGER DEFAULT 1,
            documents_count INTEGER DEFAULT 0,
            added_at TEXT NOT NULL
        )
    )");

    // Metadatos de documentos indexados
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS documents_meta (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            file_path TEXT NOT NULL UNIQUE,
            file_hash TEXT NOT NULL,
            chunk_count INTEGER DEFAULT 0,
            status TEXT DEFAULT 'indexed',
            indexed_at TEXT NOT NULL
        )
    )");

    // Settings de aplicacion
    g_db->exec(R"(
        CREATE TABLE IF NOT EXISTS app_settings (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL
        )
    )");

    // Indices
    g_db->exec("CREATE INDEX IF NOT EXISTS idx_messages_conv ON conversation_messages(conversation_id)");
    g_db->exec("CREATE INDEX IF NOT EXISTS idx_messages_ts ON conversation_messages(timestamp)");
    g_db->exec("CREATE INDEX IF NOT EXISTS idx_docs_path ON documents_meta(file_path)");

    log_debug("Tablas de base de datos creadas/verificadas");
}

void DBManager::run_migrations() {
    // Se ejecuta dentro de la transaccion IMMEDIATE de initialize, antes de
    // crear tablas faltantes, para conservar cualquier copia recuperable.
    auto exists = [](const std::string& name) {
        SQLite::Statement q(*g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
        q.bind(1, name);
        return q.executeStep();
    };
    auto columns = [](const std::string& table) {
        std::vector<std::tuple<std::string, std::string, int, int>> result;
        SQLite::Statement q(*g_db, "PRAGMA table_info(" + table + ")");
        while (q.executeStep()) result.emplace_back(q.getColumn(1).getString(), q.getColumn(2).getString(), q.getColumn(3).getInt(), q.getColumn(5).getInt());
        return result;
    };
    auto has_column = [&](const std::string& table, const std::string& column) {
        for (const auto& col : columns(table)) if (std::get<0>(col) == column) return true;
        return false;
    };
    struct TemporaryTable {
        const char* name;
        std::vector<std::tuple<std::string, std::string, int, int>> shape;
    };
    const std::array<TemporaryTable, 4> temporary = {{
        {"model_settings", {{"key", "TEXT", 0, 1}, {"value", "TEXT", 1, 0}}},
        {"user_settings", {{"key", "TEXT", 0, 1}, {"value", "TEXT", 1, 0}}},
        {"memory", {{"key", "TEXT", 0, 1}, {"value", "TEXT", 1, 0}}},
        {"documents_meta", {{"id", "INTEGER", 0, 1}, {"file_path", "TEXT", 1, 0},
                            {"file_hash", "TEXT", 1, 0}, {"chunk_count", "INTEGER", 0, 0},
                            {"status", "TEXT", 0, 0}, {"indexed_at", "TEXT", 1, 0}}},
    }};
    for (const auto& spec : temporary) {
        const std::string base = spec.name;
        const std::string temp = base + "_new";
        if (!exists(temp)) continue;
        if (columns(temp) != spec.shape)
            throw std::runtime_error("Tabla temporal con esquema inesperado: " + temp);
        if (base == "documents_meta") {
            bool unique_path = false;
            SQLite::Statement indexes(*g_db, "PRAGMA index_list(documents_meta_new)");
            while (indexes.executeStep()) {
                if (indexes.getColumn(2).getInt() == 0 || indexes.getColumn(4).getInt() != 0) continue;
                const std::string index_name = indexes.getColumn(1).getString();
                // Los nombres de indices proceden de SQLite, no de la entrada HTTP.
                SQLite::Statement info(*g_db, "SELECT name FROM pragma_index_info(?) ORDER BY seqno");
                info.bind(1, index_name);
                if (info.executeStep() && info.getColumn(0).getString() == "file_path" && !info.executeStep())
                    unique_path = true;
            }
            if (!unique_path) throw std::runtime_error("Tabla temporal sin indice unico: " + temp);
        }
        if (!exists(base)) {
            g_db->exec("ALTER TABLE " + temp + " RENAME TO " + base);
            continue;
        }
        auto row_count = [](const std::string& table) {
            SQLite::Statement q(*g_db, "SELECT COUNT(*) FROM " + table);
            q.executeStep();
            return q.getColumn(0).getInt64();
        };
        const auto temp_rows = row_count(temp);
        const auto base_rows = row_count(base);
        if (temp_rows == 0) {
            g_db->exec("DROP TABLE " + temp);
        } else if (base_rows == 0 && columns(base) == spec.shape) {
            g_db->exec("DROP TABLE " + base);
            g_db->exec("ALTER TABLE " + temp + " RENAME TO " + base);
        } else {
            // Solo descartar staging cuando representa exactamente la proyeccion
            // de la migracion anterior. COUNT y unicidad impiden que EXCEPT
            // disimule filas duplicadas o claves nulas.
            std::string key;
            std::string source_projection;
            std::string staging_projection;
            std::string invalid_extra = "0";
            if (base == "documents_meta" && has_column(base, "file_size")) {
                key = "file_path";
                source_projection = "file_path, COALESCE(file_hash, ''), COALESCE(chunk_count, 0), COALESCE(status, 'indexed'), indexed_at";
                staging_projection = "file_path, file_hash, chunk_count, status, indexed_at";
                // datetime('now') de una migracion previa no puede reproducirse.
                invalid_extra = "indexed_at IS NULL";
            } else if ((base == "model_settings" || base == "user_settings") && has_column(base, "setting_key")) {
                key = "setting_key";
                source_projection = "setting_key, COALESCE(setting_value, '')";
                staging_projection = "key, value";
            } else if (base == "memory" && has_column(base, "id") && has_column(base, "key")) {
                key = "key";
                source_projection = "key, COALESCE(value, '')";
                staging_projection = "key, value";
            } else if (columns(base) == spec.shape) {
                key = base == "documents_meta" ? "file_path" : "key";
                source_projection = base == "documents_meta"
                    ? "id, file_path, file_hash, chunk_count, status, indexed_at"
                    : "key, value";
                staging_projection = source_projection;
            } else {
                throw std::runtime_error("Copias de migracion ambiguas: " + base + " y " + temp);
            }
            auto any_row = [](const std::string& sql) {
                SQLite::Statement q(*g_db, sql);
                return q.executeStep();
            };
            const std::string staging_key = base == "documents_meta" ? "file_path" : "key";
            const bool invalid = base_rows != temp_rows ||
                any_row("SELECT 1 FROM " + base + " WHERE " + key + " IS NULL OR " + invalid_extra + " LIMIT 1") ||
                any_row("SELECT 1 FROM " + base + " GROUP BY " + key + " HAVING COUNT(*) > 1 LIMIT 1") ||
                any_row("SELECT 1 FROM " + temp + " WHERE " + staging_key + " IS NULL LIMIT 1") ||
                any_row("SELECT 1 FROM " + temp + " GROUP BY " + staging_key + " HAVING COUNT(*) > 1 LIMIT 1");
            if (invalid ||
                any_row("SELECT 1 FROM (SELECT " + source_projection + " FROM " + base +
                        " EXCEPT SELECT " + staging_projection + " FROM " + temp + ") LIMIT 1") ||
                any_row("SELECT 1 FROM (SELECT " + staging_projection + " FROM " + temp +
                        " EXCEPT SELECT " + source_projection + " FROM " + base + ") LIMIT 1"))
                throw std::runtime_error("Copias de migracion ambiguas: " + base + " y " + temp);
            g_db->exec("DROP TABLE " + temp);
        }
    }

    if (exists("conversation_threads") && !has_column("conversation_threads", "revision"))
        g_db->exec("ALTER TABLE conversation_threads ADD COLUMN revision INTEGER NOT NULL DEFAULT 0");

    for (const auto* table : {"model_settings", "user_settings"}) {
        const std::string base = table;
        if (!exists(base) || !has_column(base, "setting_key")) continue;
        const std::string temp = base + "_new";
        {
            SQLite::Statement invalid(*g_db, "SELECT 1 FROM " + base + " WHERE setting_key IS NULL LIMIT 1");
            if (invalid.executeStep()) throw std::runtime_error("Clave nula en " + base);
        }
        g_db->exec("CREATE TABLE " + temp + " (key TEXT PRIMARY KEY, value TEXT NOT NULL)");
        // Abortamos ante claves duplicadas o nulas en lugar de perder filas.
        g_db->exec("INSERT INTO " + temp + " (key, value) SELECT setting_key, COALESCE(setting_value, '') FROM " + base);
        g_db->exec("DROP TABLE " + base);
        g_db->exec("ALTER TABLE " + temp + " RENAME TO " + base);
    }
    if (exists("memory") && has_column("memory", "id") && has_column("memory", "key")) {
        {
            SQLite::Statement invalid(*g_db, "SELECT 1 FROM memory WHERE key IS NULL LIMIT 1");
            if (invalid.executeStep()) throw std::runtime_error("Clave nula en memory");
        }
        g_db->exec("CREATE TABLE memory_new (key TEXT PRIMARY KEY, value TEXT NOT NULL)");
        g_db->exec("INSERT INTO memory_new (key, value) SELECT key, COALESCE(value, '') FROM memory");
        g_db->exec("DROP TABLE memory");
        g_db->exec("ALTER TABLE memory_new RENAME TO memory");
    }
    if (exists("documents_meta") && has_column("documents_meta", "file_size")) {
        g_db->exec(R"(CREATE TABLE documents_meta_new (
            id INTEGER PRIMARY KEY AUTOINCREMENT, file_path TEXT NOT NULL UNIQUE,
            file_hash TEXT NOT NULL, chunk_count INTEGER DEFAULT 0,
            status TEXT DEFAULT 'indexed', indexed_at TEXT NOT NULL))");
        g_db->exec(R"(INSERT INTO documents_meta_new (file_path, file_hash, chunk_count, status, indexed_at)
            SELECT file_path, COALESCE(file_hash, ''), COALESCE(chunk_count, 0),
                   COALESCE(status, 'indexed'), COALESCE(indexed_at, datetime('now')) FROM documents_meta)");
        g_db->exec("DROP TABLE documents_meta");
        g_db->exec("ALTER TABLE documents_meta_new RENAME TO documents_meta");
    }
    // qa_history se conserva: no hay migracion que justifique eliminarla.
}

// ============================================================================
// Conversaciones
// ============================================================================
std::string DBManager::create_conversation(const std::string& title) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::string id = generate_uuid();
    std::string now = current_timestamp();

    SQLite::Statement query(*g_db,
        "INSERT INTO conversation_threads (id, title, created_at, updated_at) VALUES (?, ?, ?, ?)");
    query.bind(1, id);
    query.bind(2, title);
    query.bind(3, now);
    query.bind(4, now);
    query.exec();

    return id;
}

std::optional<ConversationThread> DBManager::get_conversation(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "SELECT id, title, created_at, updated_at, metadata FROM conversation_threads WHERE id = ?");
    query.bind(1, id);

    if (query.executeStep()) {
        ConversationThread thread;
        thread.id = query.getColumn(0).getString();
        thread.title = query.getColumn(1).getString();
        thread.created_at = query.getColumn(2).getString();
        thread.updated_at = query.getColumn(3).getString();
        thread.metadata = query.getColumn(4).getString();
        return thread;
    }
    return std::nullopt;
}

std::vector<ConversationThread> DBManager::list_conversations(
    int limit, int offset, const std::string& title_query) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::vector<ConversationThread> result;
    // SQLite lower() solo pliega ASCII. Las sustituciones cubren las letras
    // espanolas usadas por la busqueda previa sin collation ni indice global.
    auto fold_spanish = [](const std::string& expression) {
        std::string folded = "lower(" + expression + ")";
        for (const auto& pair : {std::pair{193, 225}, std::pair{201, 233},
                                 std::pair{205, 237}, std::pair{211, 243},
                                 std::pair{218, 250}, std::pair{220, 252},
                                 std::pair{209, 241}}) {
            folded = "replace(" + folded + ",char(" + std::to_string(pair.first) +
                     "),char(" + std::to_string(pair.second) + "))";
        }
        return folded;
    };
    // instr realiza busqueda literal: %, _ y la barra no son comodines.
    std::string sql = "SELECT id, title, created_at, updated_at, metadata FROM conversation_threads ";
    if (!title_query.empty())
        sql += "WHERE instr(" + fold_spanish("COALESCE(title, '')") + ", " + fold_spanish("?") + ") > 0 ";
    sql += "ORDER BY updated_at DESC, id DESC LIMIT ? OFFSET ?";
    SQLite::Statement query(*g_db, sql);
    int index = 1;
    if (!title_query.empty()) query.bind(index++, title_query);
    query.bind(index++, limit);
    query.bind(index, offset);

    while (query.executeStep()) {
        ConversationThread thread;
        thread.id = query.getColumn(0).getString();
        thread.title = query.getColumn(1).getString();
        thread.created_at = query.getColumn(2).getString();
        thread.updated_at = query.getColumn(3).getString();
        thread.metadata = query.getColumn(4).getString();
        result.push_back(std::move(thread));
    }
    return result;
}

bool DBManager::update_conversation_title(const std::string& id, const std::string& title) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "UPDATE conversation_threads SET title = ?, updated_at = ? WHERE id = ?");
    query.bind(1, title);
    query.bind(2, current_timestamp());
    query.bind(3, id);
    return query.exec() > 0;
}

void DBManager::delete_conversation(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "DELETE FROM conversation_threads WHERE id = ?");
    query.bind(1, id);
    query.exec();
}

int DBManager::delete_conversations(const std::vector<std::string>& ids) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    if (ids.empty()) return 0;

    SQLite::Transaction tx(*g_db);
    SQLite::Statement query(*g_db, "DELETE FROM conversation_threads WHERE id = ?");

    int deleted = 0;
    for (const auto& id : ids) {
        query.reset();
        query.clearBindings();
        query.bind(1, id);
        deleted += query.exec();
    }

    tx.commit();
    return deleted;
}

static std::string normalize_attachment_names(const std::string& names, const std::string& role) {
    if (names.empty()) return "[]";
    const auto value = json::parse(names, nullptr, false);
    if (!value.is_array() || value.size() > 5 ||
        (!value.empty() && role != "user") ||
        !std::all_of(value.begin(), value.end(), [](const json& name) { return name.is_string(); }))
        throw std::invalid_argument("Nombres de adjuntos invalidos");
    return value.dump();
}

int64_t DBManager::add_message(const std::string& conversation_id, const std::string& role,
                             const std::string& content, const std::string& metadata,
                             std::optional<int64_t> expected_revision,
                             const std::string& attachment_names_json,
                             const std::string& agent_transcript) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
    SQLite::Statement existing(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    existing.bind(1, conversation_id);
    if (!existing.executeStep()) return MESSAGE_CONVERSATION_NOT_FOUND;
    if (expected_revision && existing.getColumn(0).getInt64() != *expected_revision) return MESSAGE_REVISION_CONFLICT;
    if (existing.getColumn(0).getInt64() == std::numeric_limits<int64_t>::max())
        throw std::overflow_error("Revision agotada");
    auto& enc = Encryption::instance();
    auto encoded = enc.encode_record(content);
    const auto names = normalize_attachment_names(attachment_names_json, role);
    const auto encoded_names = names == "[]" ? std::make_pair(names, 1) : enc.encode_record(names);

    SQLite::Statement query(*g_db,
        "INSERT INTO conversation_messages (conversation_id, role, content, timestamp, metadata, content_format, attachment_names, attachment_names_format) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
    query.bind(1, conversation_id);
    query.bind(2, role);
    query.bind(3, encoded.first);
    query.bind(4, current_timestamp());
    query.bind(5, metadata);
    query.bind(6, encoded.second);
    query.bind(7, encoded_names.first);
    query.bind(8, encoded_names.second);
    query.exec();

    if (!agent_transcript.empty()) {
        const auto transcript = enc.encode_record(agent_transcript);
        SQLite::Statement save(*g_db, "INSERT INTO conversation_agent_transcripts (message_id, content, content_format) VALUES (?, ?, ?)");
        save.bind(1, g_db->getLastInsertRowid());
        save.bind(2, transcript.first);
        save.bind(3, transcript.second);
        save.exec();
    }

    SQLite::Statement update(*g_db,
        "UPDATE conversation_threads SET updated_at = ?, revision = revision + 1 WHERE id = ?");
    update.bind(1, current_timestamp());
    update.bind(2, conversation_id);
    update.exec();
    SQLite::Statement revision(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    revision.bind(1, conversation_id);
    if (!revision.executeStep()) throw std::runtime_error("Conversacion no encontrada");
    int64_t value = revision.getColumn(0).getInt64();
    tx.commit();
    return value;
}

std::vector<ConversationMessage> DBManager::get_messages(const std::string& conversation_id,
                                                          int limit) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    std::vector<ConversationMessage> result;

    SQLite::Statement query(*g_db,
        "SELECT id, conversation_id, role, content, timestamp, metadata, content_format, attachment_names, attachment_names_format "
        "FROM conversation_messages WHERE conversation_id = ? "
        "ORDER BY id DESC LIMIT ?");
    query.bind(1, conversation_id);
    query.bind(2, limit);

    while (query.executeStep()) {
        ConversationMessage msg;
        msg.id = query.getColumn(0).getInt64();
        msg.conversation_id = query.getColumn(1).getString();
        msg.role = query.getColumn(2).getString();
        msg.content = enc.decode_record(query.getColumn(3).getString(), query.getColumn(6).getInt());
        msg.timestamp = query.getColumn(4).getString();
        msg.metadata = query.getColumn(5).getString();
        msg.attachment_names_json = enc.decode_record(query.getColumn(7).getString(), query.getColumn(8).getInt());
        result.push_back(std::move(msg));
    }

    std::reverse(result.begin(), result.end());
    return result;
}

void DBManager::clear_messages(const std::string& conversation_id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
    SQLite::Statement current(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    current.bind(1, conversation_id);
    if (current.executeStep() && current.getColumn(0).getInt64() == std::numeric_limits<int64_t>::max())
        throw std::overflow_error("Revision agotada");
    SQLite::Statement query(*g_db,
        "DELETE FROM conversation_messages WHERE conversation_id = ?");
    query.bind(1, conversation_id);
    query.exec();
    SQLite::Statement update(*g_db, "UPDATE conversation_threads SET revision = revision + 1, updated_at = ? WHERE id = ?");
    update.bind(1, current_timestamp());
    update.bind(2, conversation_id);
    update.exec();
    tx.commit();
}

std::optional<int64_t> DBManager::get_conversation_revision(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement q(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    q.bind(1, id);
    if (!q.executeStep()) return std::nullopt;
    return q.getColumn(0).getInt64();
}

std::optional<ConversationSnapshot> DBManager::get_conversation_snapshot(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db);
    SQLite::Statement thread(*g_db, "SELECT id, title, created_at, updated_at, metadata, revision FROM conversation_threads WHERE id = ?");
    thread.bind(1, id);
    if (!thread.executeStep()) return std::nullopt;
    ConversationSnapshot snapshot;
    snapshot.thread.id = thread.getColumn(0).getString();
    snapshot.thread.title = thread.getColumn(1).getString();
    snapshot.thread.created_at = thread.getColumn(2).getString();
    snapshot.thread.updated_at = thread.getColumn(3).getString();
    snapshot.thread.metadata = thread.getColumn(4).getString();
    snapshot.revision = thread.getColumn(5).getInt64();
    SQLite::Statement query(*g_db, "SELECT id, conversation_id, role, content, timestamp, metadata, content_format, attachment_names, attachment_names_format FROM conversation_messages WHERE conversation_id = ? ORDER BY id ASC");
    query.bind(1, id);
    while (query.executeStep()) {
        ConversationMessage msg;
        msg.id = query.getColumn(0).getInt64();
        msg.conversation_id = query.getColumn(1).getString();
        msg.role = query.getColumn(2).getString();
        msg.content = Encryption::instance().decode_record(query.getColumn(3).getString(), query.getColumn(6).getInt());
        msg.timestamp = query.getColumn(4).getString();
        msg.metadata = query.getColumn(5).getString();
        msg.attachment_names_json = Encryption::instance().decode_record(query.getColumn(7).getString(), query.getColumn(8).getInt());
        snapshot.messages.push_back(std::move(msg));
    }
    tx.commit();
    return snapshot;
}

ReplaceMessagesResult DBManager::replace_messages(const std::string& id, int64_t expected_revision,
                                                   const std::vector<ConversationMessage>& messages) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
    SQLite::Statement current(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    current.bind(1, id);
    if (!current.executeStep()) return {ReplaceMessagesStatus::not_found, 0};
    const int64_t revision = current.getColumn(0).getInt64();
    if (revision != expected_revision) return {ReplaceMessagesStatus::conflict, revision};
    if (revision == std::numeric_limits<int64_t>::max()) throw std::overflow_error("Revision agotada");
    // Conservar el prefijo comun evita reescribir sus IDs, fechas, metadata y ciphertext.
    size_t prefix = 0;
    int64_t last_preserved_id = 0;
    {
        SQLite::Statement old(*g_db, "SELECT id, role, content, content_format, attachment_names, attachment_names_format, metadata FROM conversation_messages WHERE conversation_id = ? ORDER BY id ASC");
        old.bind(1, id);
        while (prefix < messages.size() && old.executeStep()) {
            const std::string role = old.getColumn(1).getString();
            std::string content = Encryption::instance().decode_record(old.getColumn(2).getString(), old.getColumn(3).getInt());
            const auto old_names = normalize_attachment_names(Encryption::instance().decode_record(old.getColumn(4).getString(), old.getColumn(5).getInt()), role);
            const bool names_supplied = !messages[prefix].attachment_names_json.empty();
            const auto new_names = names_supplied
                ? normalize_attachment_names(messages[prefix].attachment_names_json, messages[prefix].role)
                : std::string{};
            if (role == "assistant" && old.getColumn(6).getString() != "structured_chat")
                content = extract_final_response_text(content);
            if (role != messages[prefix].role || content != messages[prefix].content ||
                (names_supplied && old_names != new_names)) break;
            last_preserved_id = old.getColumn(0).getInt64();
            ++prefix;
        }
    }
    SQLite::Statement remove(*g_db, "DELETE FROM conversation_messages WHERE conversation_id = ? AND id > ?");
    remove.bind(1, id);
    remove.bind(2, last_preserved_id);
    remove.exec();
    SQLite::Statement add(*g_db, "INSERT INTO conversation_messages (conversation_id, role, content, timestamp, metadata, content_format, attachment_names, attachment_names_format) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
    for (size_t i = prefix; i < messages.size(); ++i) {
        const auto& msg = messages[i];
        add.reset(); add.clearBindings();
        add.bind(1, id); add.bind(2, msg.role);
        auto encoded = Encryption::instance().encode_record(msg.content);
        const auto names = normalize_attachment_names(msg.attachment_names_json, msg.role);
        const auto encoded_names = names == "[]" ? std::make_pair(names, 1) : Encryption::instance().encode_record(names);
        add.bind(3, encoded.first);
        add.bind(4, current_timestamp()); add.bind(5, msg.metadata); add.bind(6, encoded.second);
        add.bind(7, encoded_names.first); add.bind(8, encoded_names.second);
        add.exec();
    }
    SQLite::Statement update(*g_db, "UPDATE conversation_threads SET revision = revision + 1, updated_at = ? WHERE id = ?");
    update.bind(1, current_timestamp()); update.bind(2, id); update.exec();
    SQLite::Statement result(*g_db, "SELECT revision FROM conversation_threads WHERE id = ?");
    result.bind(1, id); result.executeStep();
    const int64_t next = result.getColumn(0).getInt64();
    tx.commit();
    return {ReplaceMessagesStatus::success, next};
}

std::vector<ConversationThread> DBManager::search_conversations(const std::string& query_str) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::vector<ConversationThread> result;
    SQLite::Statement query(*g_db,
        "SELECT DISTINCT t.id, t.title, t.created_at, t.updated_at, t.metadata "
        "FROM conversation_threads t "
        "LEFT JOIN conversation_messages m ON t.id = m.conversation_id "
        "WHERE t.title LIKE ? OR m.content LIKE ? "
        "ORDER BY t.updated_at DESC LIMIT 50");

    std::string search = "%" + query_str + "%";
    query.bind(1, search);
    query.bind(2, search);

    while (query.executeStep()) {
        ConversationThread thread;
        thread.id = query.getColumn(0).getString();
        thread.title = query.getColumn(1).getString();
        thread.created_at = query.getColumn(2).getString();
        thread.updated_at = query.getColumn(3).getString();
        thread.metadata = query.getColumn(4).getString();
        result.push_back(std::move(thread));
    }
    return result;
}

std::optional<std::string> DBManager::get_conversation_metadata(const std::string& id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "SELECT metadata FROM conversation_threads WHERE id = ?");
    query.bind(1, id);
    if (query.executeStep()) {
        return query.getColumn(0).getString();
    }
    return std::nullopt;
}

void DBManager::update_conversation_metadata(const std::string& id, const std::string& metadata) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "UPDATE conversation_threads SET metadata = ?, updated_at = ? WHERE id = ?");
    query.bind(1, metadata);
    query.bind(2, current_timestamp());
    query.bind(3, id);
    query.exec();
}

// ============================================================================
// Memoria key-value
// ============================================================================
void DBManager::set_memory(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    // La clave se guarda en claro: AES-GCM usa IV aleatorio, asi que una
    // clave encriptada nunca volveria a coincidir en un WHERE key = ?.
    // Solo el valor es sensible.
    const auto encoded = enc.encode_record(value);
    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO memory (key, value, value_format) VALUES (?, ?, ?)");
    query.bind(1, key);
    query.bind(2, encoded.first);
    query.bind(3, encoded.second);
    query.exec();
}

std::optional<std::string> DBManager::get_memory(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    SQLite::Statement query(*g_db, "SELECT value, value_format FROM memory WHERE key = ?");
    query.bind(1, key);
    if (query.executeStep()) {
        return enc.decode_record(query.getColumn(0).getString(), query.getColumn(1).getInt());
    }
    return std::nullopt;
}

std::unordered_map<std::string, std::string> DBManager::get_all_memory() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    std::unordered_map<std::string, std::string> result;
    SQLite::Statement query(*g_db, "SELECT key, value, value_format FROM memory");
    while (query.executeStep()) {
        // Las claves se guardan siempre en claro para poder consultarlas con
        // WHERE key = ?. Solo los valores pueden estar cifrados.
        std::string k = query.getColumn(0).getString();
        std::string v = enc.decode_record(query.getColumn(1).getString(), query.getColumn(2).getInt());
        result[k] = v;
    }
    return result;
}

void DBManager::delete_memory(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "DELETE FROM memory WHERE key = ?");
    query.bind(1, key);
    query.exec();
}

// ============================================================================
// Configuracion de usuario
// ============================================================================
void DBManager::set_user_setting(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    bool is_sensitive = SENSITIVE_USER_SETTINGS.count(key) > 0;
    auto encoded = is_sensitive ? enc.encode_record(value) : std::make_pair(value, 1);

    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO user_settings (key, value, value_format) VALUES (?, ?, ?)");
    query.bind(1, key);
    query.bind(2, encoded.first);
    query.bind(3, encoded.second);
    query.exec();
}

std::optional<std::string> DBManager::get_user_setting(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    SQLite::Statement query(*g_db, "SELECT value, value_format FROM user_settings WHERE key = ?");
    query.bind(1, key);
    if (query.executeStep()) {
        std::string value = query.getColumn(0).getString();
        bool is_sensitive = SENSITIVE_USER_SETTINGS.count(key) > 0;
        return is_sensitive ? enc.decode_record(value, query.getColumn(1).getInt(), key == "profile_picture") : value;
    }
    return std::nullopt;
}

std::unordered_map<std::string, std::string> DBManager::get_all_user_settings() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    auto& enc = Encryption::instance();
    std::unordered_map<std::string, std::string> result;
    SQLite::Statement query(*g_db, "SELECT key, value, value_format FROM user_settings");
    while (query.executeStep()) {
        std::string key = query.getColumn(0).getString();
        std::string value = query.getColumn(1).getString();
        bool is_sensitive = SENSITIVE_USER_SETTINGS.count(key) > 0;
        result[key] = is_sensitive ? enc.decode_record(value, query.getColumn(2).getInt(), key == "profile_picture") : value;
    }
    return result;
}

void DBManager::delete_user_setting(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "DELETE FROM user_settings WHERE key = ?");
    query.bind(1, key);
    query.exec();
}

// ============================================================================
// Configuracion de modelos (NO encriptada)
// ============================================================================
void DBManager::set_model_setting(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO model_settings (key, value) VALUES (?, ?)");
    query.bind(1, key);
    query.bind(2, value);
    query.exec();
}

std::optional<std::string> DBManager::get_model_setting(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "SELECT value FROM model_settings WHERE key = ?");
    query.bind(1, key);
    if (query.executeStep()) {
        return query.getColumn(0).getString();
    }
    return std::nullopt;
}

std::unordered_map<std::string, std::string> DBManager::get_all_model_settings() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::unordered_map<std::string, std::string> result;
    SQLite::Statement query(*g_db, "SELECT key, value FROM model_settings");
    while (query.executeStep()) {
        result[query.getColumn(0).getString()] = query.getColumn(1).getString();
    }
    return result;
}

// ============================================================================
// Rutas de documentos
// ============================================================================
int64_t DBManager::add_document_path(const std::string& path) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "INSERT OR IGNORE INTO document_paths (path, added_at) VALUES (?, ?)");
    query.bind(1, path);
    query.bind(2, current_timestamp());
    query.exec();
    return g_db->getLastInsertRowid();
}

std::vector<DocumentPath> DBManager::get_document_paths() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::vector<DocumentPath> result;
    SQLite::Statement query(*g_db,
        "SELECT id, path, enabled, documents_count, added_at FROM document_paths ORDER BY added_at");
    while (query.executeStep()) {
        DocumentPath dp;
        dp.id = query.getColumn(0).getInt64();
        dp.path = query.getColumn(1).getString();
        dp.enabled = query.getColumn(2).getInt() != 0;
        dp.documents_count = query.getColumn(3).getInt();
        dp.added_at = query.getColumn(4).getString();
        result.push_back(std::move(dp));
    }
    return result;
}

void DBManager::update_document_path(int64_t id, bool enabled) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "UPDATE document_paths SET enabled = ? WHERE id = ?");
    query.bind(1, enabled ? 1 : 0);
    query.bind(2, id);
    query.exec();
}

void DBManager::delete_document_path(int64_t id) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "DELETE FROM document_paths WHERE id = ?");
    query.bind(1, id);
    query.exec();
}

// ============================================================================
// Metadatos de documentos
// ============================================================================
void DBManager::insert_document_meta(const std::string& file_path,
                                      const std::string& file_hash, int chunk_count) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO documents_meta (file_path, file_hash, chunk_count, status, indexed_at) "
        "VALUES (?, ?, ?, 'indexed', ?)");
    query.bind(1, file_path);
    query.bind(2, file_hash);
    query.bind(3, chunk_count);
    query.bind(4, current_timestamp());
    query.exec();
}

std::unordered_map<std::string, std::string> DBManager::get_all_document_hashes() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    std::unordered_map<std::string, std::string> result;
    SQLite::Statement query(*g_db,
        "SELECT file_path, file_hash FROM documents_meta WHERE status = 'indexed'");
    while (query.executeStep()) {
        result[query.getColumn(0).getString()] = query.getColumn(1).getString();
    }
    return result;
}

void DBManager::delete_document_meta(const std::string& file_path) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "DELETE FROM documents_meta WHERE file_path = ?");
    query.bind(1, file_path);
    query.exec();
}

void DBManager::update_document_status(const std::string& file_path, const std::string& status) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "UPDATE documents_meta SET status = ? WHERE file_path = ?");
    query.bind(1, status);
    query.bind(2, file_path);
    query.exec();
}

json DBManager::get_document_stats() {
    std::lock_guard<std::mutex> lock(db_mutex_);
    json stats;

    SQLite::Statement total_q(*g_db, "SELECT COUNT(*) FROM documents_meta WHERE status = 'indexed'");
    if (total_q.executeStep()) stats["total_documents"] = total_q.getColumn(0).getInt();

    SQLite::Statement chunks_q(*g_db, "SELECT SUM(chunk_count) FROM documents_meta WHERE status = 'indexed'");
    if (chunks_q.executeStep()) stats["total_chunks"] = chunks_q.getColumn(0).getInt();

    SQLite::Statement paths_q(*g_db, "SELECT COUNT(*) FROM document_paths WHERE enabled = 1");
    if (paths_q.executeStep()) stats["active_paths"] = paths_q.getColumn(0).getInt();

    return stats;
}

// ============================================================================
// Settings de app
// ============================================================================
void DBManager::set_app_setting(const std::string& key, const std::string& value) {
    // El estado de cifrado solo cambia mediante la operacion que sincroniza
    // persistencia y memoria; el endpoint generico no puede saltarse el control.
    if (key == "encryption_enabled") {
        if (value != "0" && value != "1") throw std::invalid_argument("Estado de cifrado invalido");
        set_encryption_enabled(value == "1");
        return;
    }
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO app_settings (key, value) VALUES (?, ?)");
    query.bind(1, key);
    query.bind(2, value);
    query.exec();
}

void DBManager::set_app_settings(const std::unordered_map<std::string, std::string>& settings) {
    if (settings.count("encryption_enabled") != 0)
        throw std::invalid_argument("El estado de cifrado requiere una operacion dedicada");
    if (settings.empty()) return;
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Transaction tx(*g_db, SQLite::TransactionBehavior::IMMEDIATE);
    SQLite::Statement query(*g_db,
        "INSERT OR REPLACE INTO app_settings (key, value) VALUES (?, ?)");
    for (const auto& [key, value] : settings) {
        query.reset();
        query.clearBindings();
        query.bind(1, key);
        query.bind(2, value);
        query.exec();
    }
    tx.commit();
}

std::optional<std::string> DBManager::get_app_setting(const std::string& key) {
    std::lock_guard<std::mutex> lock(db_mutex_);
    SQLite::Statement query(*g_db, "SELECT value FROM app_settings WHERE key = ?");
    query.bind(1, key);
    if (query.executeStep()) {
        return query.getColumn(0).getString();
    }
    return std::nullopt;
}

} // namespace alfred
