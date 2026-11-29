using System.Collections.ObjectModel;

namespace Alfred.UI.Services;

public sealed record StarterModelOption(
    string Label,
    string RepoId,
    string FileName,
    long EstimatedBytes,
    string License);

public static class StarterModelCatalog
{
    // Estos tamanos son orientativos; la descarga utiliza el tamano publicado
    // por el repositorio en la revision resuelta al seleccionar el modelo.
    public static IReadOnlyList<StarterModelOption> Models { get; } =
        new ReadOnlyCollection<StarterModelOption>(
        [
            new("Menor consumo", "Qwen/Qwen2.5-0.5B-Instruct-GGUF",
                "qwen2.5-0.5b-instruct-q4_k_m.gguf", 491_000_000L, "Apache-2.0"),
            new("Equilibrado", "Qwen/Qwen2.5-1.5B-Instruct-GGUF",
                "qwen2.5-1.5b-instruct-q4_k_m.gguf", 1_120_000_000L, "Apache-2.0")
        ]);

    // Solo esta accion explicita consulta la red; enumerar Models es local.
    public static async Task<HfGgufFile?> ResolveAsync(
        StarterModelOption option, HuggingFaceService service, CancellationToken ct = default)
    {
        ArgumentNullException.ThrowIfNull(option);
        ArgumentNullException.ThrowIfNull(service);
        var files = await service.ListGgufFilesAsync(option.RepoId, ct);
        return files.FirstOrDefault(file =>
            string.Equals(file.FileName, option.FileName, StringComparison.Ordinal));
    }
}
