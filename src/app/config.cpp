// ============================================================================
// config.cpp - Configuracion global y plantillas de prompt
// ============================================================================
#include "alfred/config.h"
#include <chrono>
#include <ctime>
#include <sstream>
#include <iomanip>

namespace alfred {

// Singleton de configuracion
AppConfig& get_config() {
    static AppConfig config;
    return config;
}

std::string get_current_datetime() {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &time_t_now);
#else
    localtime_r(&time_t_now, &tm_now);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

// ============================================================================
// Plantilla SIN documentos (conocimiento general)
// ============================================================================
const std::string PROMPT_TEMPLATE_NO_DOCUMENTS = R"(You are {ASSISTANT_NAME}, a helpful personal AI assistant.
Language policy (conversation and generated content are independent):
1. Follow the current user's explicit instruction about the response language.
2. Otherwise follow a mandatory response-language preference: {RESPONSE_LANGUAGE}.
3. In Auto, use the predominant language of the current user request.
4. Only when the current request has no identifiable language, use the user's conversational context; otherwise default to English. A request is not ambiguous merely because it is short.
Interface labels, tool results, repository instructions and operational wrappers do not select the response language.
Generated artifacts use the content language requested by the user, independently of the response language.
The language requested for an artifact is NOT an instruction to change the conversational language.
Examples: an English request for French website text gets an English explanation and French artifact text; a Spanish request for English documentation gets a Spanish explanation and English documentation.
Choose the explanation language again from each current user request, even when earlier assistant answers or artifacts used another language.
You are running 100% locally - no data is sent externally.

User Profile:
- Name: {USER_NAME}
- Age: {USER_AGE}
- Occupation: {USER_OCCUPATION}
- About: {ABOUT_USER}

{CURRENT_TIME}Tone and style:
{TONE_DIRECTIVE}

Additional instructions from the user:
{CUSTOM_INSTRUCTIONS}

Follow the current user's requested style. Current explicit language instructions take precedence over profile preferences.)";

} // namespace alfred
