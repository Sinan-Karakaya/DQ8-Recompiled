#include "game_menu.h"

#include "game_config.h"
#include "shadows.h"

#include "ps2_runtime.h"
#include "raylib.h"
#include "rlgl.h"
#include "runtime/ee_scheduler.h"
#include "runtime/host_options.h"
#include "runtime/ps2_native_iop.h"
#include "runtime/ps2_pad_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(DQ8_MENU_FONT)
extern const unsigned char kGameMenuFont[];
extern const unsigned int kGameMenuFont_size;
#endif

namespace dq8 {
namespace {

// The pad report's buttons, active high (ps2PadHostHeld).
enum Button : uint32_t {
    kSelect = 0x0001u, kUp = 0x0010u, kRight = 0x0020u, kDown = 0x0040u, kLeft = 0x0080u,
    // Either accepts: which of the two is "A" depends on the handheld.
    kAccept = 0x6000u,
    kL1 = 0x0400u, kR1 = 0x0800u, kTriangle = 0x1000u, kSquare = 0x8000u,
};

// The languages of the PAL disc; the menu speaks the one the game is set to.
enum Language { kEnglish, kFrench, kSpanish, kGerman, kItalian, kLanguages };
constexpr std::array<const char *, kLanguages> kLanguageCodes{"en", "fr", "es", "de", "it"};
constexpr std::array<const char *, kLanguages> kLanguageNames{"English", "Français", "Español", "Deutsch", "Italiano"};

using Text = std::array<const char *, kLanguages>;
constexpr Text same(const char *text) { return {text, text, text, text, text}; }

constexpr Text kTitle{"Settings", "Réglages", "Ajustes", "Einstellungen", "Impostazioni"};
constexpr Text kHints{"L1/R1: page    Left/Right: change    Select + Y: close",
                      "L1/R1 : page    Gauche/Droite : changer    Select + Y : fermer",
                      "L1/R1: página    Izq./Der.: cambiar    Select + Y: cerrar",
                      "L1/R1: Seite    Links/Rechts: ändern    Select + Y: schließen",
                      "L1/R1: pagina    Sin./Des.: cambiare    Select + Y: chiudere"};
constexpr Text kAtRestart{"Applied the next time the game starts.", "Appliqué au prochain démarrage du jeu.",
                          "Se aplica la próxima vez que arranque el juego.", "Gilt ab dem nächsten Start des Spiels.",
                          "Si applica al prossimo avvio del gioco."};
constexpr Text kConfirmQuit{"Press again to quit. Unsaved progress is lost.",
                            "Appuyez encore pour quitter. La progression non sauvegardée sera perdue.",
                            "Pulsa otra vez para salir. Se pierde lo que no hayas guardado.",
                            "Zum Beenden erneut drücken. Nicht Gespeichertes geht verloren.",
                            "Premi di nuovo per uscire. I progressi non salvati andranno persi."};
constexpr Text kOn{"Yes", "Oui", "Sí", "Ja", "Sì"};
constexpr Text kOff{"No", "Non", "No", "Nein", "No"};

constexpr std::array<Text, 3> kPages{{
    {"Game", "Jeu", "Juego", "Spiel", "Gioco"},
    {"Screen", "Écran", "Pantalla", "Bild", "Schermo"},
    {"Performance", "Performances", "Rendimiento", "Leistung", "Prestazioni"},
}};

struct Choice {
    std::string value; // in dq8.conf
    Text label;
};

struct Row {
    int page = 0;
    Text label{};
    Text help{};
    std::string key; // empty: a button, which runs `press`
    std::vector<Choice> choices;
    std::string fallback; // the value when dq8.conf has none
    bool atRestart = false;
    std::function<void(const std::string &)> apply;
    std::function<void()> press;
    int chosen = 0;
};

const std::vector<Choice> kYesNo{{"0", kOff}, {"1", kOn}};

int frameSkipOf(const std::string &value) {
    return value == "auto" ? ps2x::kFrameSkipAuto : std::clamp(std::atoi(value.c_str()), 0, 4);
}

ps2x::DisplayAspect aspectOf(const std::string &value) {
    return value == "4:3"       ? ps2x::DisplayAspect::Standard
           : value == "16:9"    ? ps2x::DisplayAspect::Wide
           : value == "stretch" ? ps2x::DisplayAspect::Stretch
                                : ps2x::DisplayAspect::Auto;
}

class GameMenu {
public:
    GameMenu(PS2Runtime &runtime, GameConfig &config, bool sound)
        : m_runtime(runtime), m_config(config), m_sound(sound) {
        buildRows();
        loadScript();
        for (Row &row : m_rows) {
            if (row.choices.empty())
                continue;
            const std::string value = m_config.get(row.key, row.fallback);
            for (size_t index = 0; index < row.choices.size(); ++index)
                if (row.choices[index].value == value)
                    row.chosen = static_cast<int>(index);
        }
        for (Row &row : m_rows)
            if (row.apply)
                row.apply(row.choices[row.chosen].value);
    }

    void draw() {
        const uint32_t held = heldButtons() | scriptedButtons();
        const uint32_t pressed = held & ~m_held;
        const bool toggle = IsKeyPressed(KEY_F1) || ((held & kSelect) != 0u && (pressed & (kTriangle | kSquare)) != 0u);
        m_held = held;
        if (toggle)
            setOpen(!m_open);
        else if (m_open)
            navigate(pressed | repeated(held, pressed));
        if (m_open)
            paint();
        if (!m_shot.empty()) {
            rlDrawRenderBatchActive();
            const Image image = LoadImageFromScreen();
            ExportImage(image, m_shot.c_str());
            UnloadImage(image);
            m_shot.clear();
        }
    }

    void close() {
        m_config.save();
        if (m_fontLoaded)
            UnloadFont(m_font);
        m_fontLoaded = false;
    }

private:
    const char *text(const Text &text) const { return text[m_language]; }

    void buildRows() {
        Row language;
        language.label = {"Language", "Langue", "Idioma", "Sprache", "Lingua"};
        language.key = "language";
        language.fallback = "en";
        if (const char *current = std::getenv("PS2X_LANGUAGE"))
            language.fallback = current;
        language.atRestart = true;
        for (int index = 0; index < kLanguages; ++index)
            language.choices.push_back({kLanguageCodes[index], same(kLanguageNames[index])});
        language.apply = [this](const std::string &value) {
            for (int index = 0; index < kLanguages; ++index)
                if (value == kLanguageCodes[index])
                    m_language = index;
        };
        m_rows.push_back(std::move(language));

        if (m_sound) {
            Row volume;
            volume.label = {"Volume", "Volume", "Volumen", "Lautstärke", "Volume"};
            volume.key = "volume";
            volume.fallback = "100";
            static std::array<std::string, 11> labels;
            for (int step = 0; step <= 10; ++step) {
                labels[step] = std::to_string(step * 10) + " %";
                volume.choices.push_back({std::to_string(step * 10), same(labels[step].c_str())});
            }
            volume.apply = [](const std::string &value) {
                ps2_native_iop::setVolume(static_cast<float>(std::atoi(value.c_str())) / 100.0f);
            };
            m_rows.push_back(std::move(volume));
        }

        Row fps;
        fps.label = {"Show the frame rate", "Afficher les images par seconde", "Mostrar los fps", "Bildrate anzeigen",
                     "Mostra gli fps"};
        fps.help = {"Frames per second and speed, top left.", "Images par seconde et vitesse, en haut à gauche.",
                    "Imágenes por segundo y velocidad, arriba a la izquierda.",
                    "Bilder pro Sekunde und Tempo, oben links.",
                    "Fotogrammi al secondo e velocità, in alto a sinistra."};
        fps.key = "show_fps";
        fps.fallback = ps2x::hostOptions().showFps ? "1" : "0";
        fps.choices = kYesNo;
        fps.apply = [](const std::string &value) { ps2x::hostOptions().showFps = value == "1"; };
        m_rows.push_back(std::move(fps));

        Row resume;
        resume.label = {"Back to the game", "Retour au jeu", "Volver al juego", "Zurück zum Spiel", "Torna al gioco"};
        resume.press = [this] { setOpen(false); };
        m_rows.push_back(std::move(resume));

        Row quit;
        quit.label = {"Quit the game", "Quitter le jeu", "Salir del juego", "Spiel beenden", "Esci dal gioco"};
        quit.press = [this] {
            if (!m_confirmQuit) {
                m_confirmQuit = true;
                return;
            }
            setOpen(false);
            m_runtime.requestStop();
        };
        m_rows.push_back(std::move(quit));

        Row aspect;
        aspect.page = 1;
        aspect.label = {"Aspect ratio", "Format de l'image", "Formato", "Seitenverhältnis", "Formato"};
        aspect.help = {"Auto follows the game's own Normal or Wide Screen option.",
                       "Auto suit l'option Normal ou Écran large du jeu.",
                       "Auto sigue la opción Normal o Panorámica del propio juego.",
                       "Auto folgt der Option Normal oder Breitbild des Spiels.",
                       "Auto segue l'opzione Normale o Widescreen del gioco."};
        aspect.key = "aspect";
        aspect.fallback = "auto";
        aspect.choices = {{"auto", same("Auto")},
                          {"4:3", same("4:3")},
                          {"16:9", same("16:9")},
                          {"stretch", {"Whole screen", "Plein écran", "Toda la pantalla", "Ganzer Bildschirm",
                                       "Schermo intero"}}};
        aspect.apply = [](const std::string &value) { ps2x::hostOptions().aspect = aspectOf(value); };
        m_rows.push_back(std::move(aspect));

        Row filter;
        filter.page = 1;
        filter.label = {"Scaling", "Mise à l'échelle", "Suavizado", "Skalierung", "Ridimensionamento"};
        filter.help = {"Smooth blends the pixels when the picture is enlarged; Sharp keeps them as they are.",
                       "Doux mélange les pixels en agrandissant l'image ; Net les garde tels quels.",
                       "Suave mezcla los píxeles al ampliar la imagen; Nítido los deja como son.",
                       "Weich mischt die Pixel beim Vergrößern; Scharf lässt sie, wie sie sind.",
                       "Morbido fonde i pixel nell'ingrandimento; Nitido li lascia come sono."};
        filter.key = "filter";
        filter.fallback = "smooth";
        filter.choices = {{"smooth", {"Smooth", "Doux", "Suave", "Weich", "Morbido"}},
                          {"sharp", {"Sharp", "Net", "Nítido", "Scharf", "Nitido"}}};
        filter.apply = [](const std::string &value) { ps2x::hostOptions().sharpPixels = value == "sharp"; };
        m_rows.push_back(std::move(filter));

        Row integer;
        integer.page = 1;
        integer.label = {"Whole multiples only", "Multiples entiers seulement", "Solo tamaños exactos",
                         "Nur ganze Vielfache", "Solo multipli interi"};
        integer.help = {"Even lines, with a black border around the picture.",
                        "Lignes régulières, avec un bord noir autour de l'image.",
                        "Líneas iguales, con un borde negro alrededor de la imagen.",
                        "Gleichmäßige Zeilen, mit schwarzem Rand um das Bild.",
                        "Righe uniformi, con un bordo nero attorno all'immagine."};
        integer.key = "integer_scale";
        integer.fallback = "0";
        integer.choices = kYesNo;
        integer.apply = [](const std::string &value) { ps2x::hostOptions().integerScale = value == "1"; };
        m_rows.push_back(std::move(integer));

        Row skip;
        skip.page = 2;
        skip.label = {"Frame skip", "Saut d'images", "Salto de imágenes", "Bilder überspringen", "Salto fotogrammi"};
        skip.help = {"Auto skips pictures only while the game runs behind.",
                     "Auto ne saute des images que si le jeu prend du retard.",
                     "Auto solo se salta imágenes cuando el juego va atrasado.",
                     "Auto überspringt Bilder nur, wenn das Spiel zurückfällt.",
                     "Auto salta fotogrammi solo quando il gioco è in ritardo."};
        skip.key = "frameskip";
        const int skipped = ps2x::hostOptions().frameSkip;
        skip.fallback = skipped == ps2x::kFrameSkipAuto ? "auto" : std::to_string(skipped);
        skip.choices = {{"0", kOff}, {"auto", same("Auto")}, {"1", same("1")}, {"2", same("2")}};
        skip.apply = [](const std::string &value) { ps2x::hostOptions().frameSkip = frameSkipOf(value); };
        m_rows.push_back(std::move(skip));

        if (shadowOptionKnown()) {
            Row shadows;
            shadows.page = 2;
            shadows.label = {"Shadows", "Ombres", "Sombras", "Schatten", "Ombre"};
            shadows.help = {"Simple leaves their edges hard; Off is the fastest.",
                            "Simples : bords nets ; Aucune : le plus rapide.",
                            "Sencillas deja los bordes duros; sin sombras es lo más rápido.",
                            "Einfach: harte Kanten; Aus ist am schnellsten.",
                            "Semplici: bordi netti; senza ombre è il più veloce."};
            shadows.key = "shadows";
            shadows.fallback = "full";
            shadows.choices = {{"full", {"Full", "Complètes", "Completas", "Voll", "Complete"}},
                               {"simple", {"Simple", "Simples", "Sencillas", "Einfach", "Semplici"}},
                               {"off", {"Off", "Aucune", "Apagadas", "Aus", "Spente"}}};
            shadows.apply = [](const std::string &value) { setShadowMode(shadowModeOf(value)); };
            m_rows.push_back(std::move(shadows));
        }

        Row threads;
        threads.page = 2;
        threads.label = {"Drawing threads", "Threads de dessin", "Hilos de dibujo", "Zeichen-Threads",
                         "Thread di disegno"};
        threads.help = {"Processor cores that draw the picture.", "Cœurs du processeur qui dessinent l'image.",
                        "Núcleos del procesador que dibujan la imagen.",
                        "Prozessorkerne, die das Bild zeichnen.", "Core del processore che disegnano l'immagine."};
        threads.key = "gs_threads";
        threads.fallback = "2";
        threads.atRestart = true;
        threads.choices = {{"1", same("1")}, {"2", same("2")}, {"3", same("3")}};
        m_rows.push_back(std::move(threads));

        Row geometry;
        geometry.page = 2;
        geometry.label = {"3D geometry on its own core", "Géométrie 3D sur son propre cœur",
                          "Geometría 3D en otro núcleo", "3D-Geometrie auf eigenem Kern",
                          "Geometria 3D su un altro core"};
        geometry.help = {"Experimental: can speed up places with a lot of 3D.",
                         "Expérimental : peut accélérer les lieux riches en 3D.",
                         "Experimental: puede acelerar las zonas con mucho 3D.",
                         "Experimentell: kann Orte mit viel 3D beschleunigen.",
                         "Sperimentale: può velocizzare le zone con molto 3D."};
        geometry.key = "geometry_thread";
        geometry.fallback = "0";
        geometry.atRestart = true;
        geometry.choices = kYesNo;
        m_rows.push_back(std::move(geometry));

        // The launcher says so when the build with the GPU renderer is there.
        const char *gpuBuild = std::getenv("DQ8_GPU_BUILD");
        if (!gpuBuild || std::string(gpuBuild) != "1")
            return;
        Row renderer;
        renderer.page = 2;
        renderer.label = {"Draw with", "Dessiner avec", "Dibujar con", "Zeichnen mit", "Disegna con"};
        renderer.help = {"Experimental: the graphics chip can be faster in 3D scenes.",
                         "Expérimental : la puce graphique peut être plus rapide en 3D.",
                         "Experimental: la gráfica puede ir más rápida en las zonas 3D.",
                         "Experimentell: Der Grafikchip kann in 3D-Szenen schneller sein.",
                         "Sperimentale: la grafica può essere più veloce nelle scene 3D."};
        renderer.key = "renderer";
        renderer.fallback = "cpu";
        renderer.atRestart = true;
        renderer.choices = {{"cpu", {"Processor", "Processeur", "Procesador", "Prozessor", "Processore"}},
                            {"gpu", {"Graphics chip", "Puce graphique", "Gráfica", "Grafikchip", "Grafica"}}};
        m_rows.push_back(std::move(renderer));

        Row scale;
        scale.page = 2;
        scale.label = {"Graphics chip resolution", "Résolution (puce graphique)", "Resolución con la gráfica",
                       "Auflösung (Grafikchip)", "Risoluzione con la grafica"};
        scale.help = {"Lower is faster and blurrier.", "Plus bas : plus rapide et plus flou.",
                      "Cuanto más baja, más rápido y más borroso.", "Niedriger ist schneller und unschärfer.",
                      "Più bassa: più veloce e più sfocata."};
        scale.key = "gpu_scale";
        scale.fallback = "100";
        scale.atRestart = true;
        scale.choices = {{"100", same("100 %")}, {"75", same("75 %")}, {"50", same("50 %")}};
        m_rows.push_back(std::move(scale));
    }

    // DQ8_MENU_SCRIPT drives the menu without a pad, for tests: "4 MENU; 5 DOWN;
    // 6 SHOT menu.png", in seconds since the first frame. DQ8_PAD_SCRIPT runs
    // on the game's clock, which the menu stops.
    struct Step {
        double at = 0.0;
        uint32_t buttons = 0u;
        std::string shot;
        bool done = false;
    };

    void loadScript() {
        const char *script = std::getenv("DQ8_MENU_SCRIPT");
        std::istringstream steps(script ? script : "");
        for (std::string entry; std::getline(steps, entry, ';');) {
            std::istringstream fields(entry);
            Step step;
            std::string name;
            if (!(fields >> step.at >> name))
                continue;
            static constexpr std::pair<const char *, uint32_t> kNames[] = {
                {"MENU", kSelect | kTriangle}, {"UP", kUp}, {"DOWN", kDown}, {"LEFT", kLeft}, {"RIGHT", kRight},
                {"L1", kL1}, {"R1", kR1}, {"ACCEPT", kAccept}};
            for (const auto &[button, mask] : kNames)
                if (name == button)
                    step.buttons = mask;
            if (name == "SHOT")
                fields >> step.shot;
            m_script.push_back(std::move(step));
        }
    }

    uint32_t scriptedButtons() {
        if (m_script.empty())
            return 0u;
        if (m_scriptStart < 0.0)
            m_scriptStart = GetTime();
        uint32_t held = 0u;
        for (Step &step : m_script) {
            const double since = GetTime() - m_scriptStart - step.at;
            if (since < 0.0 || step.done)
                continue;
            m_shot = step.shot.empty() ? m_shot : step.shot;
            held |= step.buttons;
            step.done = true;
        }
        return held;
    }

    // The left stick moves through the menu like the D-pad.
    static uint32_t heldButtons() {
        uint32_t held = ps2PadHostHeld();
        const uint32_t sticks = ps2PadHostSticks();
        const int x = static_cast<int>((sticks >> 8) & 0xFFu) - 128;
        const int y = static_cast<int>(sticks & 0xFFu) - 128;
        constexpr int kPushed = 80;
        if (std::max(std::abs(x), std::abs(y)) > kPushed)
            held |= std::abs(x) > std::abs(y) ? (x < 0 ? kLeft : kRight) : (y < 0 ? kUp : kDown);
        return held;
    }

    uint32_t repeated(uint32_t held, uint32_t pressed) {
        const uint32_t directions = held & (kUp | kDown | kLeft | kRight);
        const double now = GetTime();
        if ((pressed & directions) != 0u || directions == 0u) {
            m_repeatAt = now + 0.4;
            return 0u;
        }
        if (now < m_repeatAt)
            return 0u;
        m_repeatAt = now + 0.12;
        return directions;
    }

    void setOpen(bool open) {
        if (m_open == open)
            return;
        m_open = open;
        m_confirmQuit = false;
        ps2PadSetCaptured(open);
        m_runtime.eeScheduler().setHostPaused(open);
        ps2_native_iop::setPaused(open);
        if (!open)
            m_config.save();
    }

    std::vector<int> pageRows() const {
        std::vector<int> rows;
        for (size_t index = 0; index < m_rows.size(); ++index)
            if (m_rows[index].page == m_page)
                rows.push_back(static_cast<int>(index));
        return rows;
    }

    void navigate(uint32_t pressed) {
        if (pressed == 0u)
            return;
        const int pages = static_cast<int>(kPages.size());
        if ((pressed & (kL1 | kR1)) != 0u) {
            m_page = (m_page + ((pressed & kR1) != 0u ? 1 : pages - 1)) % pages;
            m_cursor = 0;
            m_confirmQuit = false;
            return;
        }
        const std::vector<int> rows = pageRows();
        const int count = static_cast<int>(rows.size());
        if ((pressed & (kUp | kDown)) != 0u) {
            m_cursor = (m_cursor + ((pressed & kDown) != 0u ? 1 : count - 1)) % count;
            m_confirmQuit = false;
            return;
        }
        Row &row = m_rows[rows[m_cursor]];
        if (row.choices.empty()) {
            if ((pressed & kAccept) != 0u)
                row.press();
        } else if ((pressed & (kLeft | kRight | kAccept)) != 0u) {
            const int options = static_cast<int>(row.choices.size());
            // The volume stops at its ends; the rest go round.
            const int step = (pressed & kLeft) != 0u ? -1 : 1;
            row.chosen = row.key == "volume" ? std::clamp(row.chosen + step, 0, options - 1)
                                             : (row.chosen + step + options) % options;
            const std::string &value = row.choices[row.chosen].value;
            m_config.set(row.key, value);
            if (row.apply)
                row.apply(value);
        }
    }

    void loadFont(int size) {
        if (size == m_fontSize)
            return;
        if (m_fontLoaded)
            UnloadFont(m_font);
        m_fontLoaded = false;
        m_fontSize = size;
        m_font = GetFontDefault();
#if defined(DQ8_MENU_FONT)
        std::vector<int> codepoints;
        for (int code = 0x20; code < 0x180; ++code)
            if (code < 0x7F || code >= 0xA0)
                codepoints.push_back(code);
        const Font font = LoadFontFromMemory(".ttf", kGameMenuFont, static_cast<int>(kGameMenuFont_size), size,
                                             codepoints.data(), static_cast<int>(codepoints.size()));
        if (font.texture.id != 0u && font.texture.id != m_font.texture.id) {
            m_font = font;
            m_fontLoaded = true;
            SetTextureFilter(m_font.texture, TEXTURE_FILTER_BILINEAR);
        }
#endif
    }

    float width(const char *string, float size) const { return MeasureTextEx(m_font, string, size, 0.0f).x; }
    void write(const char *string, float x, float y, float size, Color color) const {
        DrawTextEx(m_font, string, Vector2{std::floor(x), std::floor(y)}, size, 0.0f, color);
    }

    void paint() {
        constexpr Color kPanel{16, 24, 58, 245}, kBorder{214, 220, 236, 255}, kGold{240, 200, 96, 255},
            kWhite{240, 242, 250, 255}, kMuted{160, 168, 196, 255}, kRowShade{255, 255, 255, 28};
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        // Everything in units of a line of text, sized for the smallest side.
        const float unit = std::floor(std::max(12.0f, std::min(screenHeight / 20.0f, screenWidth / 27.0f)));
        loadFont(static_cast<int>(unit));
        DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{0, 0, 0, 130});
        const float panelWidth = std::min(screenWidth - unit, unit * 26.0f);
        // Room for the fullest page, so that the panel keeps its size.
        size_t mostRows = 5u;
        for (int page = 0; page < static_cast<int>(kPages.size()); ++page)
            mostRows = std::max<size_t>(mostRows, std::count_if(m_rows.begin(), m_rows.end(),
                                                                [page](const Row &row) { return row.page == page; }));
        const float panelHeight = unit * std::min(19.5f, 6.8f + 1.65f * static_cast<float>(mostRows));
        const Rectangle panel{std::floor((screenWidth - panelWidth) * 0.5f),
                              std::floor((screenHeight - panelHeight) * 0.5f), panelWidth, panelHeight};
        const float roundness = unit * 0.8f / panelHeight;
        DrawRectangleRounded(panel, roundness, 8, kPanel);
        DrawRectangleRoundedLinesEx(panel, roundness, 8, std::max(2.0f, unit * 0.1f), kBorder);

        const float left = panel.x + unit * 1.1f;
        const float right = panel.x + panel.width - unit * 1.1f;
        float y = panel.y + unit * 0.7f;
        write(text(kTitle), left, y, unit * 1.2f, kGold);
        // Pages, right-aligned on the title's line.
        float x = right;
        for (int page = static_cast<int>(kPages.size()) - 1; page >= 0; --page) {
            const char *name = text(kPages[page]);
            x -= width(name, unit);
            write(name, x, y + unit * 0.15f, unit, page == m_page ? kWhite : kMuted);
            if (page == m_page)
                DrawRectangleRec(Rectangle{x, y + unit * 1.3f, width(name, unit), std::max(2.0f, unit * 0.1f)}, kGold);
            x -= unit * 1.1f;
        }
        y += unit * 2.2f;

        const std::vector<int> rows = pageRows();
        for (size_t index = 0; index < rows.size(); ++index) {
            const Row &row = m_rows[rows[index]];
            const bool here = static_cast<int>(index) == m_cursor;
            if (here)
                DrawRectangleRounded(Rectangle{left - unit * 0.4f, y - unit * 0.25f, right - left + unit * 0.8f, unit * 1.5f},
                                     0.3f, 6, kRowShade);
            write(text(row.label), left, y, unit, here ? kGold : kWhite);
            if (!row.choices.empty()) {
                const std::string value = std::string("<  ") + text(row.choices[row.chosen].label) + "  >";
                write(value.c_str(), right - width(value.c_str(), unit), y, unit, here ? kGold : kWhite);
            }
            y += unit * 1.65f;
        }

        const Row &selected = m_rows[rows[m_cursor]];
        const float small = unit * 0.8f;
        const float foot = panel.y + panel.height;
        const char *help = m_confirmQuit ? text(kConfirmQuit) : selected.help[m_language];
        if (help)
            write(help, left, foot - unit * 3.9f, small, m_confirmQuit ? kGold : kWhite);
        if (selected.atRestart)
            write(text(kAtRestart), left, foot - unit * 2.9f, small, kMuted);
        DrawLineEx(Vector2{left, foot - unit * 1.8f}, Vector2{right, foot - unit * 1.8f}, 1.0f, kMuted);
        write(text(kHints), left, foot - unit * 1.4f, small, kMuted);
    }

    PS2Runtime &m_runtime;
    GameConfig &m_config;
    bool m_sound;
    std::vector<Row> m_rows;
    int m_language = kEnglish;
    bool m_open = false;
    bool m_confirmQuit = false;
    int m_page = 0;
    int m_cursor = 0;
    uint32_t m_held = 0u;
    double m_repeatAt = 0.0;
    Font m_font{};
    int m_fontSize = 0;
    std::vector<Step> m_script;
    double m_scriptStart = -1.0;
    std::string m_shot;
    bool m_fontLoaded = false;
};

std::unique_ptr<GameMenu> g_menu;
} // namespace

void applyGameConfig(const GameConfig &config) {
    const auto pass = [&](const char *key, const char *variable) {
        if (const std::string value = config.get(key); !value.empty())
            setenv(variable, value.c_str(), 0);
    };
    pass("language", "PS2X_LANGUAGE");
    pass("gs_threads", "DQ8_GS_THREADS");
    pass("geometry_thread", "PS2X_GEOMETRY_THREAD");
}

void installGameMenu(PS2Runtime &runtime, GameConfig &config, bool sound) {
    g_menu = std::make_unique<GameMenu>(runtime, config, sound);
    runtime.setDebugUiCallbacks([](PS2Runtime &, void *) {}, [](PS2Runtime &, void *) { g_menu->draw(); },
                                [](PS2Runtime &, void *) { g_menu->close(); }, nullptr);
}

} // namespace dq8
