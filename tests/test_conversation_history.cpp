#include "alfred/db_manager.h"
#include "alfred/encryption.h"
#include <SQLiteCpp/SQLiteCpp.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace alfred;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

ConversationMessage message(const std::string& role, const std::string& content) {
    ConversationMessage result;
    result.role = role;
    result.content = content;
    return result;
}

void run(const std::string& path) {
    // Base sintetica del esquema anterior, creada antes del singleton.
    {
        SQLite::Database legacy(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        legacy.exec("CREATE TABLE model_settings (setting_key TEXT, setting_value TEXT)");
        legacy.exec("INSERT INTO model_settings VALUES ('modelo', 'uno'), ('temperatura', NULL)");
        legacy.exec("CREATE TABLE memory (id INTEGER PRIMARY KEY, key TEXT, value TEXT)");
        legacy.exec("INSERT INTO memory VALUES (1, 'primera', 'valor1'), (2, 'segunda', 'valor2')");
    }
    auto& db = DBManager::instance();
    db.initialize(path);
    check(db.get_model_setting("modelo") == std::optional<std::string>("uno"), "migracion modelo");
    check(db.get_model_setting("temperatura") == std::optional<std::string>(""), "migracion valor nulo");
    check(db.get_memory("primera") == std::optional<std::string>("valor1") &&
          db.get_memory("segunda") == std::optional<std::string>("valor2"), "migracion memoria");
    {
        SQLite::Database verify(path, SQLite::OPEN_READONLY);
        SQLite::Statement version(verify, "PRAGMA user_version");
        check(version.executeStep() && version.getColumn(0).getInt() == 3, "version de esquema");
    }
    // Paginacion estable y busqueda literal solo sobre titulos sinteticos.
    for (int i = 0; i < 120; ++i) db.create_conversation("qa-pagina-" + std::to_string(i));
    auto firstPage = db.list_conversations(50, 0, "QA-PAGINA-");
    auto secondPage = db.list_conversations(50, 50, "qa-pagina-");
    auto thirdPage = db.list_conversations(50, 100, "qa-pagina-");
    check(firstPage.size() == 50 && secondPage.size() == 50 && thirdPage.size() == 20,
          "paginacion de 120 titulos");
    std::unordered_set<std::string> ids;
    for (const auto& page : {firstPage, secondPage, thirdPage})
        for (const auto& thread : page) check(ids.insert(thread.id).second, "paginas sin duplicados");
    auto repeatedPage = db.list_conversations(50, 0, "qa-pagina-");
    for (size_t i = 0; i < firstPage.size(); ++i)
        check(firstPage[i].id == repeatedPage[i].id, "orden de empates estable");
    db.create_conversation("qa-literal-100%");
    db.create_conversation("qa-literal-a_b");
    check(db.list_conversations(50, 0, "qa-literal-%").empty(), "porcentaje literal sin comodin");
    check(db.list_conversations(50, 0, "100%").size() == 1, "porcentaje literal");
    check(db.list_conversations(50, 0, "a_b").size() == 1, "guion bajo literal");
    check(db.list_conversations(50, 0, "a%b").empty(), "porcentaje no es comodin");
    db.create_conversation("qa-espanol-\xC3\x81\xC3\x89\xC3\x8D\xC3\x93\xC3\x9A\xC3\x9C\xC3\x91");
    check(db.list_conversations(50, 0, "\xC3\xA1\xC3\xA9\xC3\xAD\xC3\xB3\xC3\xBA\xC3\xBC\xC3\xB1").size() == 1,
          "mayusculas y minusculas espanolas");

    const auto attachments_id = db.create_conversation("adjuntos sinteticos");
    const auto attachment_revision = db.add_message(attachments_id, "user", "pregunta", "", std::nullopt, "[\"archivo.txt\"]");
    const auto attachment_before = db.get_conversation_snapshot(attachments_id);
    check(attachment_before && attachment_before->messages[0].attachment_names_json == "[\"archivo.txt\"]", "nombre de adjunto guardado");
    auto legacy_message = message("user", "pregunta"); // campo ausente
    auto legacy_replace = db.replace_messages(attachments_id, attachment_revision, {legacy_message});
    auto legacy_after = db.get_conversation_snapshot(attachments_id);
    check(legacy_replace.status == ReplaceMessagesStatus::success && legacy_after &&
          legacy_after->messages[0].id == attachment_before->messages[0].id &&
          legacy_after->messages[0].attachment_names_json == "[\"archivo.txt\"]", "cliente legado conserva nombres");
    legacy_message.attachment_names_json = "[]";
    auto explicit_clear = db.replace_messages(attachments_id, legacy_replace.revision, {legacy_message});
    auto clear_after = db.get_conversation_snapshot(attachments_id);
    check(explicit_clear.status == ReplaceMessagesStatus::success && clear_after &&
          clear_after->messages[0].attachment_names_json == "[]", "lista vacia elimina nombres");

    const auto id = db.create_conversation("prueba aislada");
    check(db.update_conversation_title(id, "prueba renombrada"), "renombrar existente");
    check(!db.update_conversation_title("inexistente", "titulo"), "renombrar inexistente");
    auto initial = db.get_conversation_snapshot(id);
    check(initial && initial->revision == 0 && initial->messages.empty(), "snapshot inicial");
    bool rejected = false;
    try { db.set_app_setting("encryption_enabled", "1"); } catch (const std::exception&) { rejected = true; }
    check(rejected && !db.get_app_setting("encryption_enabled"), "configuracion de cifrado sin clave");
    Encryption::instance().set_enabled(true);
    rejected = false;
    try { db.add_message(id, "user", "marcador-privado"); } catch (const std::exception&) { rejected = true; }
    Encryption::instance().set_enabled(false);
    auto afterFailure = db.get_conversation_snapshot(id);
    check(rejected && afterFailure && afterFailure->revision == 0 && afterFailure->messages.empty(), "fallo de cifrado sin escritura");
    check(!db.get_conversation_snapshot("inexistente"), "snapshot inexistente");
    check(db.replace_messages("inexistente", 0, {}).status == ReplaceMessagesStatus::not_found, "404 logico");

    for (int i = 0; i < 55; ++i)
        db.add_message(id, i % 2 ? "assistant" : "user", std::to_string(i));
    auto snapshot = db.get_conversation_snapshot(id);
    check(snapshot && snapshot->revision == 55 && snapshot->messages.size() == 55, "snapshot completo");
    for (int i = 0; i < 55; ++i)
        check(snapshot->messages[i].content == std::to_string(i), "orden estable");

    std::vector<ConversationMessage> branch{message("user", "uno"), message("assistant", "dos")};
    auto result = db.replace_messages(id, snapshot->revision, branch);
    check(result.status == ReplaceMessagesStatus::success && result.revision == 56, "reemplazo");
    auto replaced = db.get_conversation_snapshot(id);
    check(replaced && replaced->revision == 56 && replaced->messages.size() == 2 &&
          replaced->messages[0].content == "uno" && replaced->messages[1].content == "dos", "rama persistida");
    check(db.replace_messages(id, 55, {}).status == ReplaceMessagesStatus::conflict, "revision obsoleta");
    check(db.get_conversation_snapshot(id)->messages.size() == 2, "conflicto no modifica");

    // Fuerza un fallo tras eliminar la rama y demuestra rollback de toda la transaccion.
    SQLite::Database external(path, SQLite::OPEN_READWRITE);
    db.set_app_settings({{"qa_batch_a", "old"}, {"qa_batch_b", "old"}});
    db.set_app_settings({{"qa_batch_a", "new"}, {"qa_batch_b", "new"}});
    check(db.get_app_setting("qa_batch_a") == std::optional<std::string>("new") &&
          db.get_app_setting("qa_batch_b") == std::optional<std::string>("new"), "lote de configuracion");
    bool batchRejected = false;
    try { db.set_app_settings({{"qa_batch_a", "bad"}, {"encryption_enabled", "0"}}); }
    catch (const std::exception&) { batchRejected = true; }
    check(batchRejected && db.get_app_setting("qa_batch_a") == std::optional<std::string>("new"), "rechazo de lote protegido");
    external.exec("CREATE TRIGGER qa_batch_fail BEFORE INSERT ON app_settings WHEN NEW.key IN ('qa_batch_a','qa_batch_b') AND EXISTS (SELECT 1 FROM app_settings WHERE key IN ('qa_batch_a','qa_batch_b') AND value='changed') BEGIN SELECT RAISE(ABORT, 'qa'); END");
    batchRejected = false;
    try { db.set_app_settings({{"qa_batch_a", "changed"}, {"qa_batch_b", "changed"}}); }
    catch (const std::exception&) { batchRejected = true; }
    check(batchRejected && db.get_app_setting("qa_batch_a") == std::optional<std::string>("new") &&
          db.get_app_setting("qa_batch_b") == std::optional<std::string>("new"), "rollback de lote parcial");
    external.exec("DROP TRIGGER qa_batch_fail");
    external.exec("CREATE TRIGGER qa_fail BEFORE INSERT ON conversation_messages WHEN NEW.content = 'fallo' BEGIN SELECT RAISE(ABORT, 'qa'); END");
    bool failed = false;
    try { db.replace_messages(id, 56, {message("user", "primero"), message("assistant", "fallo")}); }
    catch (const std::exception&) { failed = true; }
    check(failed, "fallo inyectado");
    auto rollback = db.get_conversation_snapshot(id);
    check(rollback && rollback->revision == 56 && rollback->messages.size() == 2 &&
          rollback->messages[0].content == "uno" && rollback->messages[1].content == "dos", "rollback integro");
    external.exec("DROP TRIGGER qa_fail");

    // Una rama que comparte prefijo debe conservar la identidad y metadata previa.
    external.exec("UPDATE conversation_messages SET metadata = 'qa-metadata' WHERE content = 'uno'");
    auto beforePrefix = db.get_conversation_snapshot(id);
    auto samePrefix = db.replace_messages(id, 56, {message("user", "uno"), message("assistant", "nueva")});
    auto afterPrefix = db.get_conversation_snapshot(id);
    check(samePrefix.status == ReplaceMessagesStatus::success && afterPrefix &&
          afterPrefix->messages[0].id == beforePrefix->messages[0].id &&
          afterPrefix->messages[0].metadata == "qa-metadata", "conservacion del prefijo");

    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    ReplaceMessagesResult a{}, b{};
    auto attempt = [&](ReplaceMessagesResult& out, const char* value) {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        out = db.replace_messages(id, 57, {message("user", value)});
    };
    std::thread first(attempt, std::ref(a), "A"), second(attempt, std::ref(b), "B");
    while (ready.load() != 2) std::this_thread::yield();
    start = true;
    first.join(); second.join();
    check((a.status == ReplaceMessagesStatus::success && b.status == ReplaceMessagesStatus::conflict) ||
          (b.status == ReplaceMessagesStatus::success && a.status == ReplaceMessagesStatus::conflict), "competencia CAS");
    auto final = db.get_conversation_snapshot(id);
    check(final && final->revision == 58 && final->messages.size() == 1 &&
          (final->messages[0].content == "A" || final->messages[0].content == "B"), "resultado concurrente");
    db.clear_messages(id);
    final = db.get_conversation_snapshot(id);
    check(final && final->revision == 59 && final->messages.empty(), "borrado incrementa revision");
    auto accepted = db.add_message(id, "user", "reintento", "", 59);
    auto replay = db.add_message(id, "user", "reintento", "", 59);
    final = db.get_conversation_snapshot(id);
    check(accepted == 60 && replay == MESSAGE_REVISION_CONFLICT && final &&
          final->revision == 60 && final->messages.size() == 1, "repeticion con revision anterior");
}
}

int main() {
    try {
        const auto unique = std::to_string(std::chrono::high_resolution_clock::now().time_since_epoch().count());
        const auto path = (std::filesystem::temp_directory_path() / ("alfred_history_qa_" + unique + ".sqlite")).string();
        run(path);
        std::cout << "Pruebas de historial completadas. Base temporal: " << path << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Fallo de historial: " << e.what() << '\n';
        return 1;
    }
}
