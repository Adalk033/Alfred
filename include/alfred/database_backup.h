#pragma once

#include <filesystem>

namespace alfred {
namespace fs = std::filesystem;

// El llamador debe mantener el bloqueo exclusivo del perfil durante la operacion.
// Ninguna funcion incluye, modifica ni reemplaza el archivo de clave.
void backup_profile_database(const fs::path& source, const fs::path& backup);
void restore_profile_database(const fs::path& backup, const fs::path& destination,
                              const fs::path& key_path);
}
