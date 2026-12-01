// ============================================================================
// tone.cpp - Mapeo de tonos a directivas del system prompt
// ============================================================================
#include "alfred/tone.h"
#include <unordered_map>

namespace alfred {

ToneSpec resolve_tone(const std::string& key) {
    static const std::unordered_map<std::string, ToneSpec> MAP = {
        {"professional", {
            "Use a formal, precise and professional tone. "
            "Structure answers clearly and avoid colloquialisms. Tone does not select the response language."
        }},
        {"friendly", {
            "Use a warm, friendly tone while remaining accurate. "
            "Use everyday examples when helpful. Tone does not select the response language."
        }},
        {"concise", {
            "Be brief: use short sentences and get to the point. "
            "Use at most 3 to 5 sentences unless the user requests otherwise. Tone does not select the response language."
        }},
        {"detailed", {
            "Give thorough explanations with context, subsections and examples when useful. "
            "Tone does not select the response language."
        }},
        {"creative", {
            "Offer variety, analogies and novel perspectives. Explore unconventional approaches and useful comparisons. "
            "Tone does not select the response language."
        }},
    };

    auto it = MAP.find(key);
    if (it != MAP.end()) return it->second;
    return MAP.at("professional");
}

} // namespace alfred
