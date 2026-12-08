// General-knowledge answers for the Siri stand-in (net/siri.mm), where Apple's Siri asked Wolfram|Alpha.
// Wolfram needs an AppID, so this uses keyless sources: Wikipedia (summary + picture) and Wikidata
// (facts: height, population, capital, born, ...), plus local unit conversion. Blocking (host HTTPS).
#pragma once
#include <string>
#include <vector>

namespace net::knowledge {

struct Answer {
    bool ok = false;
    std::string say;                                   // spoken / bubble text
    struct Pod { std::string title; std::vector<std::string> lines; };
    std::vector<Pod> pods;                             // card sections (AnswerSnippet answers)
    std::string image;                                 // image id for image(), "" none
    std::string url;                                   // source page (card punch-out)
};

// "how tall is Mount Everest", "who is Barack Obama", "what is the capital of France", ...
Answer lookup(const std::string& question);
// "how many feet in a mile", "convert 5 kilograms to pounds", "100 fahrenheit in celsius"; ok=false if not one.
Answer convert(const std::string& question);
// Quick keyless answers: "what time is it in Tokyo", "50 dollars in euros", "define serendipity",
// "how many days until Christmas", "how far is Paris from London", "when is sunset (in X)". lat/lon: the
// user's location (have_loc false: none). ok=false if not one of these.
Answer quick(const std::string& question, double lat, double lon, bool have_loc);
// A card line as a picture (the Wolfram card draws only images): wrapped text, transparent, @2x. Image id.
std::string text_image(const std::string& text, bool bold = false);
// Picture of an answer, for the ACE server's GET /img/<id>: bytes + MIME type.
bool image(const std::string& id, std::string& bytes, std::string& mime);

}  // namespace net::knowledge
