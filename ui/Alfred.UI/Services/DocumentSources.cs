using System.Text;
using System.Text.RegularExpressions;

namespace Alfred.UI.Services;

public sealed record DocumentSourcePage(int? PageNumber, string Text);
public sealed record DocumentSourceFile(string Name, IReadOnlyList<DocumentSourcePage> Pages);
public sealed record DocumentSourceFragment(
    string Id, string FileName, int? PageNumber, int? StartLine, int? EndLine, string Text);
public sealed record DocumentSourcePayload(string Name, string Content);
public sealed record DocumentSourceResult(
    IReadOnlyList<DocumentSourcePayload> Payload, IReadOnlyList<DocumentSourceFragment> Fragments);

/// <summary>Prepara referencias locales; no conserva archivos ni accede a rutas o red.</summary>
public static class DocumentSources
{
    private const int MaxFragmentChars = 1200;
    private const int MaxFragmentsPerFile = 4;
    private static readonly Regex Terms = new(@"[\p{L}\p{N}]+", RegexOptions.CultureInvariant);
    private static readonly HashSet<string> CommonTerms = new(StringComparer.OrdinalIgnoreCase)
    {
        "al", "con", "cuál", "cual", "como", "cómo", "de", "del", "el", "en", "es", "la", "las", "lo", "los",
        "para", "por", "qué", "que", "se", "su", "sus", "un", "una", "and", "for", "in", "is", "of", "the", "to", "what"
    };

    public static DocumentSourceResult Build(string question, IReadOnlyList<DocumentSourceFile> files)
    {
        ArgumentNullException.ThrowIfNull(files);
        var terms = Terms.Matches(question ?? "")
            .Select(match => match.Value)
            .Where(term => term.Length >= 2 && !CommonTerms.Contains(term))
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        var selected = new List<DocumentSourceFragment>();
        var payloads = new List<DocumentSourcePayload>();
        for (int fileIndex = 0; fileIndex < files.Count; fileIndex++)
        {
            var file = files[fileIndex];
            string name = SafeName(file.Name);
            var candidates = new List<DocumentSourceFragment>();
            foreach (var page in file.Pages)
            {
                if (page.PageNumber is <= 0) throw new ArgumentOutOfRangeException(nameof(files), "Numero de pagina invalido.");
                foreach (var chunk in ChunkPage(page))
                {
                    if (string.IsNullOrWhiteSpace(chunk.Text)) continue;
                    candidates.Add(new DocumentSourceFragment(
                        $"F{fileIndex + 1}-{candidates.Count + 1}", name, page.PageNumber,
                        page.PageNumber == null ? chunk.StartLine : null,
                        page.PageNumber == null ? chunk.EndLine : null, chunk.Text));
                }
            }

            var best = candidates.Select((fragment, index) => new
                {
                    Fragment = fragment,
                    Index = index,
                    Score = Score(fragment.Text, terms)
                })
                .OrderByDescending(item => item.Score)
                .ThenBy(item => item.Index)
                .Take(MaxFragmentsPerFile)
                .OrderBy(item => item.Index)
                .Select(item => item.Fragment)
                .ToList();
            if (best.Count == 0) continue;

            var payload = new StringBuilder("Cita los identificadores de los fragmentos utilizados, por ejemplo [F1-1].\n");
            foreach (var fragment in best)
            {
                string location = fragment.PageNumber is int page
                    ? $"página {page}"
                    : fragment.StartLine == fragment.EndLine
                        ? $"línea {fragment.StartLine}"
                        : $"líneas {fragment.StartLine}-{fragment.EndLine}";
                payload.Append('[').Append(fragment.Id).Append("] ")
                    .Append(fragment.FileName).Append(" — ").Append(location).Append('\n')
                    .Append(fragment.Text).Append("\n\n");
            }
            payloads.Add(new DocumentSourcePayload(name, payload.ToString()));
            selected.AddRange(best);
        }
        return new DocumentSourceResult(payloads.AsReadOnly(), selected.AsReadOnly());
    }

    private static int Score(string text, HashSet<string> terms)
    {
        if (terms.Count == 0) return 0;
        var matches = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (Match match in Terms.Matches(text))
            if (terms.Contains(match.Value)) matches.Add(match.Value);
        return matches.Count;
    }

    private static IEnumerable<(int StartLine, int EndLine, string Text)> ChunkPage(DocumentSourcePage page)
    {
        string text = (page.Text ?? "").Replace("\r\n", "\n").Replace('\r', '\n');
        var lines = text.Split('\n');
        var chunk = new StringBuilder();
        int start = 1;
        int end = 1;
        for (int lineIndex = 0; lineIndex < lines.Length; lineIndex++)
        {
            string line = lines[lineIndex];
            int offset = 0;
            do
            {
                if (chunk.Length == 0) start = lineIndex + 1;
                int separator = chunk.Length > 0 ? 1 : 0;
                int room = MaxFragmentChars - chunk.Length - separator;
                if (room <= 0)
                {
                    yield return (start, end, chunk.ToString());
                    chunk.Clear();
                    continue;
                }
                int count = Math.Min(room, line.Length - offset);
                if (count > 0 && offset + count < line.Length &&
                    char.IsHighSurrogate(line[offset + count - 1]) && char.IsLowSurrogate(line[offset + count]))
                    count--;
                if (count == 0 && offset < line.Length)
                {
                    // Hay una pareja sustituta al borde: iniciar otro fragmento.
                    yield return (start, end, chunk.ToString());
                    chunk.Clear();
                    continue;
                }
                if (separator != 0) chunk.Append('\n');
                chunk.Append(line, offset, count);
                offset += count;
                end = lineIndex + 1;
                if (offset < line.Length)
                {
                    yield return (start, end, chunk.ToString());
                    chunk.Clear();
                }
            } while (offset < line.Length);
        }
        if (chunk.Length > 0) yield return (start, end, chunk.ToString());
    }

    private static string SafeName(string name)
    {
        string value = (name ?? "").Replace('\\', '/');
        value = value[(value.LastIndexOf('/') + 1)..];
        value = new string(value.Where(c => !char.IsControl(c)).ToArray());
        return string.IsNullOrWhiteSpace(value) ? "Documento" : value;
    }
}
