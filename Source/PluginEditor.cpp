#include "PluginEditor.h"
#include "BinaryData.h"
#include "StreamOutput.h"

#if JucePlugin_Build_Standalone
 #include <juce_audio_devices/juce_audio_devices.h>
 #include <juce_audio_utils/juce_audio_utils.h>
 #include <juce_audio_plugin_client/Standalone/juce_StandaloneFilterWindow.h>

static juce::AudioDeviceManager* getStandaloneDeviceManager()
{
    if (auto* holder = juce::StandalonePluginHolder::getInstance())
        return &holder->deviceManager;
    return nullptr;
}

//==============================================================================
// Preferred audio devices: what the USER last picked, stored separately from JUCE's own
// "audioSetup" so an automatic fallback (device unplugged / busy at launch) never overwrites it.
namespace PreferredAudio
{
    static bool isAvailable (juce::AudioDeviceManager& dm, const juce::String& name, bool isInput)
    {
        if (name.isEmpty()) return false;
        if (auto* type = dm.getCurrentDeviceTypeObject())
            return type->getDeviceNames (isInput).contains (name);
        return false;
    }

    // userChoice = the change came from you (audio settings dialog or the buffer picker): always saved.
    // Otherwise (launch / unplug) a side is only saved if it isn't a fallback away from your device.
    static void record (juce::AudioDeviceManager& dm, juce::PropertySet& s, bool userChoice)
    {
        if (dm.getCurrentAudioDevice() == nullptr) return;
        const auto setup = dm.getAudioDeviceSetup();
        const auto prefIn = s.getValue ("emberPrefInput"), prefOut = s.getValue ("emberPrefOutput");

        const bool inFallback  = ! userChoice && prefIn.isNotEmpty()  && setup.inputDeviceName  != prefIn  && ! isAvailable (dm, prefIn, true);
        const bool outFallback = ! userChoice && prefOut.isNotEmpty() && setup.outputDeviceName != prefOut && ! isAvailable (dm, prefOut, false);

        if (! inFallback)
        {
            s.setValue ("emberPrefInput", setup.inputDeviceName);
            s.setValue ("emberPrefInputChannels", setup.inputChannels.toString (2));
        }
        if (! outFallback)
        {
            s.setValue ("emberPrefOutput", setup.outputDeviceName);
            s.setValue ("emberPrefOutputChannels", setup.outputChannels.toString (2));
        }
        if (! inFallback && ! outFallback)
        {
            s.setValue ("emberPrefRate", setup.sampleRate);
            s.setValue ("emberPrefBuffer", setup.bufferSize);
        }
    }

    static bool restore (juce::AudioDeviceManager& dm, juce::PropertySet& s)
    {
        const auto prefIn = s.getValue ("emberPrefInput"), prefOut = s.getValue ("emberPrefOutput");
        if (prefIn.isEmpty() && prefOut.isEmpty()) return false;

        auto setup = dm.getAudioDeviceSetup();
        bool change = false;

        if (prefIn.isNotEmpty() && setup.inputDeviceName != prefIn && isAvailable (dm, prefIn, true))
        {
            setup.inputDeviceName = prefIn;
            setup.inputChannels.parseString (s.getValue ("emberPrefInputChannels", "1"), 2);
            setup.useDefaultInputChannels = setup.inputChannels.isZero();
            change = true;
        }
        if (prefOut.isNotEmpty() && setup.outputDeviceName != prefOut && isAvailable (dm, prefOut, false))
        {
            setup.outputDeviceName = prefOut;
            setup.outputChannels.parseString (s.getValue ("emberPrefOutputChannels", "11"), 2);
            setup.useDefaultOutputChannels = setup.outputChannels.isZero();
            change = true;
        }
        if (! change) return false;

        if (const double rate = s.getDoubleValue ("emberPrefRate", 0.0); rate > 0.0) setup.sampleRate = rate;
        if (const int buf = s.getIntValue ("emberPrefBuffer", 0); buf > 0)           setup.bufferSize = buf;

        return dm.setAudioDeviceSetup (setup, true).isEmpty();
    }
}

// Drop to the smallest buffer >= minSize the device offers (if that's lower than now).
static void applyLowLatencyBuffer (juce::AudioDeviceManager& dm, int minSize)
{
    auto* dev = dm.getCurrentAudioDevice();
    if (dev == nullptr) return;

    int best = dev->getCurrentBufferSizeSamples();
    for (int s : dev->getAvailableBufferSizes())
        if (s >= minSize && s < best)
            best = s;

    if (best != dev->getCurrentBufferSizeSamples())
    {
        auto setup = dm.getAudioDeviceSetup();
        setup.bufferSize = best;
        dm.setAudioDeviceSetup (setup, true);
    }
}

#if JUCE_WINDOWS
// Plain "Windows Audio" runs on a fixed ~10 ms period the buffer box can't change, and DirectSound adds
// far more. Move either to WASAPI low-latency mode on the same devices; keep the old mode if that fails.
static bool useLowLatencyWindowsAudio (juce::AudioDeviceManager& dm)
{
    const auto oldType = dm.getCurrentAudioDeviceType();
    if (oldType != "Windows Audio" && oldType != "DirectSound") return false;
    const auto oldSetup = dm.getAudioDeviceSetup();

    dm.setCurrentAudioDeviceType ("Windows Audio (Low Latency Mode)", true);
    if (dm.getCurrentAudioDeviceType() == oldType) return false;   // this Windows doesn't offer it

    if (dm.setAudioDeviceSetup (oldSetup, true).isEmpty() && dm.getCurrentAudioDevice() != nullptr)
    {
        applyLowLatencyBuffer (dm, 64);
        return true;
    }

    dm.setCurrentAudioDeviceType (oldType, true);
    dm.setAudioDeviceSetup (oldSetup, true);
    return false;
}

// Your interface's own ASIO driver beats every Windows mode. Wrappers and onboard drivers
// (ASIO4ALL, FlexASIO, Generic, Realtek) don't, so those are left for you to pick by hand.
static bool useAsioDriver (juce::AudioDeviceManager& dm)
{
    const auto oldType = dm.getCurrentAudioDeviceType();
    if (oldType == "ASIO") return false;

    juce::String pick;
    for (auto* t : dm.getAvailableDeviceTypes())
        if (t->getTypeName() == "ASIO")
        {
            t->scanForDevices();
            for (auto& n : t->getDeviceNames())
                if (! (n.containsIgnoreCase ("ASIO4ALL") || n.containsIgnoreCase ("FlexASIO")
                        || n.containsIgnoreCase ("Generic") || n.containsIgnoreCase ("Realtek")))
                { pick = n; break; }
        }
    if (pick.isEmpty()) return false;

    const auto oldSetup = dm.getAudioDeviceSetup();
    dm.setCurrentAudioDeviceType ("ASIO", true);
    auto setup = dm.getAudioDeviceSetup();
    setup.inputDeviceName = setup.outputDeviceName = pick;   // ASIO: one driver does both
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = true;

    if (dm.getCurrentAudioDeviceType() == "ASIO"
         && dm.setAudioDeviceSetup (setup, true).isEmpty() && dm.getCurrentAudioDevice() != nullptr)
    {
        applyLowLatencyBuffer (dm, 64);
        return true;
    }

    // busy (a DAW has it) or won't open: stay where you were
    dm.setCurrentAudioDeviceType (oldType, true);
    dm.setAudioDeviceSetup (oldSetup, true);
    return false;
}
#endif
#endif

//==============================================================================

//==============================================================================
namespace Palette
{
    const juce::Colour bg      { 0xff0b0c0f };
    const juce::Colour bar     { 0xff111216 };
    const juce::Colour panel   { 0xff17181d };
    const juce::Colour border  { 0xff2a2c33 };
    const juce::Colour accent  { 0xffff7a1a };
    const juce::Colour hot     { 0xffffb14a };
    const juce::Colour cream   { 0xffeceae6 };
    const juce::Colour text    { 0xffe8e8ea };
    const juce::Colour muted   { 0xff7d7f88 };
    const juce::Colour good    { 0xff7fe08a };
    const juce::Colour danger  { 0xffd8382c };
}

static juce::Colour accentOf (const juce::Component& c, juce::Colour fallback = Palette::accent)
{
    const auto v = c.getProperties()["accent"];
    return v.isVoid() ? fallback : juce::Colour ((juce::uint32) (juce::int64) v);
}

static void setAccent (juce::Component& c, juce::Colour col)
{
    c.getProperties().set ("accent", (juce::int64) col.getARGB());
}

static juce::Font spaced (float height, bool bold, float kerning)
{
    juce::Font f (juce::FontOptions (height, bold ? juce::Font::bold : juce::Font::plain));
    f.setExtraKerningFactor (kerning);
    return f;
}

// Engraved caps for hardware lettering: Copperplate on the Mac, Copperplate Gothic on Windows, else the default bold
static juce::Font engraved (float height, float kerning)
{
    static const juce::String face = []
    {
        const auto names = juce::Font::findAllTypefaceNames();
        for (auto* n : { "Copperplate", "Copperplate Gothic Bold" })
            if (names.contains (n)) return juce::String (n);
        return juce::String();
    }();
    juce::Font f (face.isNotEmpty() ? juce::FontOptions (face, height, juce::Font::bold) : juce::FontOptions (height, juce::Font::bold));
    f.setExtraKerningFactor (kerning);
    return f;
}


// Fine surface textures, made once: tolex grain and woven grille cloth
static const juce::Image& tolexTexture()
{
    static juce::Image img = []
    {
        juce::Image im (juce::Image::ARGB, 192, 192, true);
        juce::Random rng (7);
        for (int y = 0; y < im.getHeight(); ++y)
            for (int x = 0; x < im.getWidth(); ++x)
            {
                const float n = rng.nextFloat();
                im.setPixelAt (x, y, n > 0.5f ? juce::Colours::white.withAlpha ((n - 0.5f) * 0.07f)
                                              : juce::Colours::black.withAlpha ((0.5f - n) * 0.30f));
            }
        return im;
    }();
    return img;
}

// Amp tolex: soft pebbled leather grain, embossed and lit from the top left. The tile wraps seamlessly.
static const juce::Image& leatherTexture()
{
    static juce::Image img = []
    {
        static constexpr int n = 256;   // static: MSVC won't let a lambda use a local constexpr without capturing it
        std::vector<float> hgt ((size_t) (n * n));
        juce::Random rng (7);
        for (auto& v : hgt) v = rng.nextFloat();
        auto at = [&hgt] (int x, int y) { return hgt[(size_t) (((y + n) % n) * n + (x + n) % n)]; };
        for (int pass = 0; pass < 4; ++pass)
        {
            std::vector<float> t (hgt.size());
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x)
                    t[(size_t) (y * n + x)] = (at (x - 1, y) + at (x + 1, y) + at (x, y - 1) + at (x, y + 1) + 2.0f * at (x, y)) / 6.0f;
            hgt.swap (t);
        }
        std::vector<float> slope ((size_t) (n * n));
        float peak = 1.0e-6f;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                peak = juce::jmax (peak, std::abs (slope[(size_t) (y * n + x)] = at (x - 1, y - 1) - at (x + 1, y + 1)));
        juce::Image im (juce::Image::ARGB, n, n, true);
        juce::Random fine (19);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
            {
                const float s = slope[(size_t) (y * n + x)] / peak + (fine.nextFloat() - 0.5f) * 0.25f;
                im.setPixelAt (x, y, s > 0.0f ? juce::Colours::white.withAlpha (juce::jmin (1.0f, s) * 0.13f)
                                              : juce::Colours::black.withAlpha (juce::jmin (1.0f, -s) * 0.55f));
            }
        return im;
    }();
    return img;
}

static const juce::Image& clothTexture()
{
    static juce::Image img = []
    {
        juce::Image im (juce::Image::ARGB, 96, 96, true);
        juce::Random rng (11);
        for (int y = 0; y < im.getHeight(); ++y)
            for (int x = 0; x < im.getWidth(); ++x)
            {
                // over-under weave: alternating 2x2 cells, lit threads and dark gaps
                const bool warp = ((x / 2) + (y / 2)) % 2 == 0;
                const bool gap = (x % 2 == 1 && y % 2 == 1);
                float a = gap ? 0.0f : (warp ? 0.10f : 0.05f);
                a += (rng.nextFloat() - 0.5f) * 0.03f;
                im.setPixelAt (x, y, gap ? juce::Colours::black.withAlpha (0.45f) : juce::Colours::white.withAlpha (juce::jmax (0.0f, a)));
            }
        return im;
    }();
    return img;
}

static void fillTextured (juce::Graphics& g, const juce::Path& area, const juce::Image& tex, float opacity = 1.0f)
{
    g.saveState();
    g.reduceClipRegion (area);
    g.setOpacity (opacity);
    g.setTiledImageFill (tex, 0, 0, opacity);
    g.fillPath (area);
    g.restoreState();
}

// Paints a component's static drawing from an image made at screen resolution; set cache = {} to redraw it.
template <typename DrawFn>
static void paintCached (juce::Component& c, juce::Graphics& g, juce::Image& cache, DrawFn&& draw)
{
    const float scale = juce::Component::getApproximateScaleFactorForComponent (&c);
    const int w = juce::jmax (1, juce::roundToInt ((float) c.getWidth() * scale));
    const int h = juce::jmax (1, juce::roundToInt ((float) c.getHeight() * scale));
    if (cache.getWidth() != w || cache.getHeight() != h)
    {
        cache = juce::Image (juce::Image::ARGB, w, h, true);
        juce::Graphics cg (cache);
        cg.addTransform (juce::AffineTransform::scale (scale));
        draw (cg);
    }
    g.drawImage (cache, c.getLocalBounds().toFloat());
}

// brushed metal: a base gradient plus fine horizontal streaks
static void fillBrushed (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour top, juce::Colour bottom, float streak)
{
    using namespace juce;
    g.setGradientFill (ColourGradient (top, r.getX(), r.getY(), bottom, r.getX(), r.getBottom(), false));
    g.fillRect (r);
    Random rng (3);
    g.saveState();
    g.reduceClipRegion (r.toNearestInt());
    for (float yy = r.getY(); yy < r.getBottom(); yy += 1.0f)
    {
        const float a = rng.nextFloat() * streak;
        g.setColour ((rng.nextBool() ? Colours::white : Colours::black).withAlpha (a));
        g.drawHorizontalLine ((int) yy, r.getX(), r.getRight());
    }
    // soft horizontal sheen
    ColourGradient sheen (Colours::white.withAlpha (0.0f), r.getX(), r.getY(), Colours::white.withAlpha (0.0f), r.getRight(), r.getY(), false);
    sheen.addColour (0.35, Colours::white.withAlpha (streak * 1.6f));
    sheen.addColour (0.55, Colours::white.withAlpha (0.0f));
    g.setGradientFill (sheen);
    g.fillRect (r);
    g.restoreState();
}

// Line icons for the tabs and preset buttons
static void drawIcon (juce::Graphics& g, const juce::String& name, juce::Rectangle<float> r, juce::Colour c)
{
    using namespace juce;
    const float s = jmin (r.getWidth(), r.getHeight());
    auto b = Rectangle<float> (s, s).withCentre (r.getCentre());
    const float w = jmax (1.4f, s * 0.075f);
    g.setColour (c);
    auto stroke = [&] (const Path& p) { g.strokePath (p, PathStrokeType (w, PathStrokeType::curved, PathStrokeType::rounded)); };
    if (name == "pedal")
    {
        auto box = b.reduced (s * 0.22f, s * 0.06f);
        g.drawRoundedRectangle (box, s * 0.08f, w);
        g.drawEllipse (Rectangle<float> (s * 0.16f, s * 0.16f).withCentre ({ box.getX() + box.getWidth() * 0.3f, box.getY() + s * 0.2f }), w * 0.8f);
        g.drawEllipse (Rectangle<float> (s * 0.16f, s * 0.16f).withCentre ({ box.getRight() - box.getWidth() * 0.3f, box.getY() + s * 0.2f }), w * 0.8f);
        g.drawEllipse (Rectangle<float> (s * 0.26f, s * 0.26f).withCentre ({ box.getCentreX(), box.getBottom() - s * 0.2f }), w);
    }
    else if (name == "amp")
    {
        auto box = b.reduced (s * 0.04f, s * 0.24f);
        g.drawRoundedRectangle (box, s * 0.06f, w);
        g.drawLine (box.getX(), box.getY() + box.getHeight() * 0.62f, box.getRight(), box.getY() + box.getHeight() * 0.62f, w * 0.8f);
        for (int i = 0; i < 4; ++i)
            g.fillEllipse (Rectangle<float> (w * 1.6f, w * 1.6f).withCentre ({ box.getX() + box.getWidth() * (0.25f + 0.17f * (float) i), box.getY() + box.getHeight() * 0.81f }));
    }
    else if (name == "cab")
    {
        auto box = b.reduced (s * 0.1f);
        g.drawRoundedRectangle (box, s * 0.06f, w);
        g.drawEllipse (box.reduced (s * 0.14f), w);
        g.fillEllipse (Rectangle<float> (s * 0.16f, s * 0.16f).withCentre (box.getCentre()));
    }
    else if (name == "eq")
    {
        for (int i = 0; i < 3; ++i)
        {
            const float x = b.getX() + s * (0.25f + 0.25f * (float) i);
            g.drawLine (x, b.getY() + s * 0.1f, x, b.getBottom() - s * 0.1f, w);
            const float y = b.getY() + s * (i == 1 ? 0.62f : i == 0 ? 0.35f : 0.45f);
            g.drawEllipse (Rectangle<float> (s * 0.17f, s * 0.17f).withCentre ({ x, y }), w);
        }
    }
    else if (name == "save")
    {
        auto box = b.reduced (s * 0.14f);
        Path p; p.startNewSubPath (box.getX(), box.getY()); p.lineTo (box.getRight() - s * 0.16f, box.getY()); p.lineTo (box.getRight(), box.getY() + s * 0.16f);
        p.lineTo (box.getRight(), box.getBottom()); p.lineTo (box.getX(), box.getBottom()); p.closeSubPath();
        stroke (p);
        g.drawRect (Rectangle<float> (box.getWidth() * 0.5f, box.getHeight() * 0.28f).withPosition (box.getX() + box.getWidth() * 0.2f, box.getY()), w * 0.8f);
        g.drawRect (Rectangle<float> (box.getWidth() * 0.6f, box.getHeight() * 0.32f).withPosition (box.getX() + box.getWidth() * 0.2f, box.getBottom() - box.getHeight() * 0.36f), w * 0.8f);
    }
    else if (name == "trash")
    {
        auto box = b.reduced (s * 0.2f, s * 0.12f);
        g.drawLine (box.getX() - s * 0.05f, box.getY() + s * 0.1f, box.getRight() + s * 0.05f, box.getY() + s * 0.1f, w);
        g.drawLine (box.getCentreX() - s * 0.08f, box.getY(), box.getCentreX() + s * 0.08f, box.getY(), w);
        Path p; p.startNewSubPath (box.getX() + s * 0.04f, box.getY() + s * 0.18f); p.lineTo (box.getX() + s * 0.08f, box.getBottom());
        p.lineTo (box.getRight() - s * 0.08f, box.getBottom()); p.lineTo (box.getRight() - s * 0.04f, box.getY() + s * 0.18f);
        stroke (p);
    }
    else if (name == "import")
    {
        Path p; p.startNewSubPath (b.getCentreX() + s * 0.05f, b.getY() + s * 0.15f); p.lineTo (b.getRight() - s * 0.15f, b.getY() + s * 0.15f);
        p.lineTo (b.getRight() - s * 0.15f, b.getBottom() - s * 0.15f); p.lineTo (b.getCentreX() + s * 0.05f, b.getBottom() - s * 0.15f);
        stroke (p);
        Path a; a.startNewSubPath (b.getX() + s * 0.12f, b.getCentreY()); a.lineTo (b.getCentreX() + s * 0.15f, b.getCentreY());
        a.startNewSubPath (b.getCentreX(), b.getCentreY() - s * 0.14f); a.lineTo (b.getCentreX() + s * 0.15f, b.getCentreY()); a.lineTo (b.getCentreX(), b.getCentreY() + s * 0.14f);
        stroke (a);
    }
    else if (name == "search")
    {
        const auto cc = b.getCentre().translated (-s * 0.07f, -s * 0.07f);
        g.drawEllipse (Rectangle<float> (s * 0.48f, s * 0.48f).withCentre (cc), w);
        g.drawLine (cc.x + s * 0.17f, cc.y + s * 0.17f, b.getRight() - s * 0.14f, b.getBottom() - s * 0.14f, w * 1.2f);
    }
    else if (name == "left" || name == "right")
    {
        const float dir = name == "left" ? -1.0f : 1.0f;
        Path p; p.startNewSubPath (b.getCentreX() - dir * s * 0.12f, b.getCentreY() - s * 0.25f);
        p.lineTo (b.getCentreX() + dir * s * 0.12f, b.getCentreY());
        p.lineTo (b.getCentreX() - dir * s * 0.12f, b.getCentreY() + s * 0.25f);
        stroke (p);
    }
}

juce::Colour EmberAmpEditor::ampAccent (int amp)
{
    static const juce::Colour cols[] = { juce::Colour (0xff4fd1c5),    // Clean: teal
                                         juce::Colour (0xffe6b04a),    // Crunch: amber
                                         juce::Colour (0xffff5a2a),    // Distortion: ember red
                                         juce::Colour (0xffa98bff) };  // Solo: violet
    return cols[juce::jlimit (0, 3, amp)];
}

//==============================================================================
EmberLookAndFeel::EmberLookAndFeel()
{
    using namespace juce;
    setColour (Slider::textBoxTextColourId, Palette::text);
    setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
    setColour (Slider::textBoxBackgroundColourId, Colours::transparentBlack);
    setColour (Label::textColourId, Palette::text);
    setColour (Label::outlineColourId, Colours::transparentBlack);
    setColour (Label::outlineWhenEditingColourId, Palette::accent);
    setColour (ComboBox::backgroundColourId, Colour (0xff15161a));
    setColour (ComboBox::outlineColourId, Colours::transparentBlack);
    setColour (ComboBox::textColourId, Palette::text);
    setColour (ComboBox::arrowColourId, Palette::muted);
    setColour (PopupMenu::backgroundColourId, Colour (0xff15161a));
    setColour (PopupMenu::textColourId, Palette::text);
    setColour (PopupMenu::highlightedBackgroundColourId, Colour (0xff2b2d35));
    setColour (PopupMenu::highlightedTextColourId, Colours::white);
    setColour (PopupMenu::headerTextColourId, Palette::muted);
    setColour (AlertWindow::backgroundColourId, Colour (0xff15161a));
    setColour (AlertWindow::textColourId, Palette::text);
    setColour (AlertWindow::outlineColourId, Palette::border);
    setColour (TextEditor::backgroundColourId, Palette::bg);
    setColour (TextEditor::textColourId, Palette::text);
    setColour (TextEditor::outlineColourId, Palette::border);
    setColour (TextEditor::focusedOutlineColourId, Palette::accent);
    setColour (TextEditor::highlightColourId, Palette::accent.withAlpha (0.45f));
    setColour (CaretComponent::caretColourId, Palette::accent);
    setColour (TextButton::textColourOffId, Palette::muted);
    setColour (TextButton::textColourOnId, Colours::white);
    setColour (ToggleButton::textColourId, Palette::text);
}

void EmberLookAndFeel::drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                                         float startAngle, float endAngle, juce::Slider& s)
{
    using namespace juce;
    const auto style = s.getProperties()["style"].toString();
    const auto accent = accentOf (s);
    const auto bounds = Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (2.0f);
    const float radius = jmin (bounds.getWidth(), bounds.getHeight()) * 0.5f;
    const auto c = bounds.getCentre();
    const float angle = startAngle + pos * (endAngle - startAngle);

    if (style == "ring")
    {
        // modern minimal knob: thin track, white value arc, dark face with a pointer line
        const float arcR = radius - 3.0f;
        Path track;  track.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, endAngle, true);
        g.setColour (Colours::white.withAlpha (0.14f));
        g.strokePath (track, PathStrokeType (2.5f, PathStrokeType::curved, PathStrokeType::rounded));
        Path value;  value.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, angle, true);
        g.setColour (Colours::white.withAlpha (0.92f));
        g.strokePath (value, PathStrokeType (2.5f, PathStrokeType::curved, PathStrokeType::rounded));

        const float fr = arcR - 7.0f;
        g.setColour (Colours::black.withAlpha (0.5f));
        g.fillEllipse (c.x - fr, c.y - fr + 2.0f, fr * 2.0f, fr * 2.0f);
        g.setGradientFill (ColourGradient (Colour (0xff23252b), c.x, c.y - fr, Colour (0xff121317), c.x, c.y + fr, false));
        g.fillEllipse (c.x - fr, c.y - fr, fr * 2.0f, fr * 2.0f);
        g.setColour (Colours::white.withAlpha (0.10f));
        g.drawEllipse (c.x - fr, c.y - fr, fr * 2.0f, fr * 2.0f, 1.0f);
        Path ptr; ptr.startNewSubPath (0.0f, -fr + 3.0f); ptr.lineTo (0.0f, -fr * 0.25f);
        ptr.applyTransform (AffineTransform::rotation (angle).translated (c.x, c.y));
        g.setColour (Colours::white);
        g.strokePath (ptr, PathStrokeType (2.2f, PathStrokeType::curved, PathStrokeType::rounded));
        return;
    }

    if (style == "stomp")
    {
        const float kr = radius * 0.8f;
        g.setColour (Colours::white.withAlpha (0.55f));
        for (int i = 0; i <= 10; ++i)
        {
            const float a = startAngle + (float) i / 10.0f * (endAngle - startAngle);
            const float r0 = kr + 1.5f, r1 = jmin (radius + 1.0f, kr + (i % 5 == 0 ? 6.0f : 4.5f));
            g.drawLine (c.x + r0 * std::sin (a), c.y - r0 * std::cos (a), c.x + r1 * std::sin (a), c.y - r1 * std::cos (a), i % 5 == 0 ? 1.3f : 0.9f);
        }
        for (int i = 3; i >= 1; --i)
        {
            g.setColour (Colours::black.withAlpha (0.18f));
            const float sp = (float) i * 1.6f;
            g.fillEllipse (Rectangle<float> (kr * 2.0f + sp * 2.0f, kr * 2.0f + sp * 2.0f).withCentre (c.translated (1.0f + sp * 0.3f, 3.0f + sp * 0.5f)));
        }
        // knurled silver skirt
        g.setGradientFill (ColourGradient (Colour (0xffe9ebee), c.x - kr * 0.5f, c.y - kr, Colour (0xff5f636a), c.x + kr * 0.4f, c.y + kr, false));
        g.fillEllipse (Rectangle<float> (kr * 2.0f, kr * 2.0f).withCentre (c));
        for (int i = 0; i < 44; ++i)
        {
            const float a = (float) i / 44.0f * MathConstants<float>::twoPi;
            g.setColour (i % 2 == 0 ? Colours::black.withAlpha (0.28f) : Colours::white.withAlpha (0.25f));
            g.drawLine (c.x + kr * 0.80f * std::sin (a), c.y - kr * 0.80f * std::cos (a), c.x + kr * 0.99f * std::sin (a), c.y - kr * 0.99f * std::cos (a), 0.8f);
        }
        // brushed top with a conical sheen that stays put while the knob turns
        const float tr = kr * 0.76f;
        g.setColour (Colour (0xffb4b8be));
        g.fillEllipse (Rectangle<float> (tr * 2.0f, tr * 2.0f).withCentre (c));
        for (int i = 0; i < 48; ++i)
        {
            const float a0 = (float) i / 48.0f * MathConstants<float>::twoPi, a1 = a0 + MathConstants<float>::twoPi / 48.0f + 0.01f;
            const float lit = std::cos (2.0f * (a0 - 0.75f));
            Path wedge; wedge.addPieSegment (Rectangle<float> (tr * 2.0f, tr * 2.0f).withCentre (c), a0, a1, 0.0f);
            g.setColour (lit > 0.0f ? Colours::white.withAlpha (lit * 0.6f) : Colours::black.withAlpha (-lit * 0.3f));
            g.fillPath (wedge);
        }
        g.setColour (Colours::black.withAlpha (0.4f));
        g.drawEllipse (Rectangle<float> (tr * 2.0f, tr * 2.0f).withCentre (c), 0.8f);
        Path ptr; ptr.startNewSubPath (0.0f, -kr * 0.96f); ptr.lineTo (0.0f, -tr * 0.25f);
        ptr.applyTransform (AffineTransform::rotation (angle).translated (c.x, c.y));
        g.setColour (Colour (0xff15161a));
        g.strokePath (ptr, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded));
        return;
    }

    if (style == "amp")
    {
        // amp faceplate knob: printed 0-10 scale, knurled black skirt, black cap with a metal insert
        const bool lightPanel = (bool) s.getProperties()["lightPanel"];
        const auto ink = lightPanel ? Colour (0xff1a1b1f) : Colour (0xffd9dbe0);
        const bool ring = (bool) s.getProperties()["arc"];
        const float kr = radius * (ring ? 0.66f : 0.6f);
        if (ring)
        {
            const float ar = radius * 0.92f;
            Path track; track.addCentredArc (c.x, c.y, ar, ar, 0.0f, startAngle, endAngle, true);
            g.setColour (ink.withAlpha (0.18f));
            g.strokePath (track, PathStrokeType (2.6f, PathStrokeType::curved, PathStrokeType::rounded));
            const bool bipolar = (bool) s.getProperties()["bipolar"];
            const float from = bipolar ? (startAngle + endAngle) * 0.5f : (bool) s.getProperties()["fromEnd"] ? endAngle : startAngle;
            Path val; val.addCentredArc (c.x, c.y, ar, ar, 0.0f, jmin (from, angle), jmax (from, angle), true);
            g.setColour (accentOf (s));
            g.strokePath (val, PathStrokeType (2.8f, PathStrokeType::curved, PathStrokeType::rounded));
        }
        g.setFont (spaced (jmax (7.5f, radius * 0.19f), true, 0.0f));
        for (int i = 0; i <= 10 && ! ring; ++i)
        {
            const float a = startAngle + (float) i / 10.0f * (endAngle - startAngle);
            const float sn = std::sin (a), cs = std::cos (a);
            g.setColour (ink.withAlpha (0.85f));
            g.drawText (String (i), Rectangle<float> (16.0f, 10.0f).withCentre ({ c.x + radius * 0.86f * sn, c.y - radius * 0.86f * cs }),
                        Justification::centred, false);
            const float r0 = kr + 2.0f, r1 = kr + (i % 5 == 0 ? 6.0f : 4.5f);
            g.drawLine (c.x + r0 * sn, c.y - r0 * cs, c.x + r1 * sn, c.y - r1 * cs, 1.0f);
        }

        // soft contact shadow, falling down-right from the key light
        for (int i = 4; i >= 1; --i)
        {
            const float spread = (float) i * 1.8f;
            g.setColour (Colours::black.withAlpha ((lightPanel ? 0.10f : 0.16f)));
            g.fillEllipse (Rectangle<float> (kr * 2.0f + spread * 2.0f, kr * 2.0f + spread * 2.0f).withCentre (c.translated (1.5f + spread * 0.4f, 3.5f + spread * 0.5f)));
        }

        // skirt: dark metal, knurled edge, a glint on the rim
        g.setGradientFill (ColourGradient (Colour (0xff4a4d54), c.x - kr * 0.4f, c.y - kr, Colour (0xff08080a), c.x + kr * 0.3f, c.y + kr, false));
        g.fillEllipse (Rectangle<float> (kr * 2.0f, kr * 2.0f).withCentre (c));
        for (int i = 0; i < 60; ++i)
        {
            const float a = (float) i / 60.0f * MathConstants<float>::twoPi;
            const float lit = 0.5f + 0.5f * std::cos (a + 0.7f);      // ridges facing the light catch it
            g.setColour ((i % 2 == 0 ? Colours::white.withAlpha (0.05f + 0.16f * lit) : Colours::black.withAlpha (0.35f)));
            g.drawLine (c.x + kr * 0.83f * std::sin (a), c.y - kr * 0.83f * std::cos (a), c.x + kr * 0.99f * std::sin (a), c.y - kr * 0.99f * std::cos (a), 0.9f);
        }
        Path rim; rim.addCentredArc (c.x, c.y, kr - 0.6f, kr - 0.6f, 0.0f, -2.3f, -0.3f, true);
        g.setColour (Colours::white.withAlpha (0.35f));
        g.strokePath (rim, PathStrokeType (1.1f, PathStrokeType::curved, PathStrokeType::rounded));

        // glossy black cap
        const float tr = kr * 0.76f;
        g.setColour (Colours::black.withAlpha (0.6f));
        g.drawEllipse (Rectangle<float> (tr * 2.0f + 1.5f, tr * 2.0f + 1.5f).withCentre (c.translated (0.0f, 0.8f)), 1.2f);
        ColourGradient capG (Colour (0xff3a3c42), c.x - tr * 0.35f, c.y - tr * 0.45f, Colour (0xff050506), c.x + tr * 0.6f, c.y + tr, true);
        g.setGradientFill (capG);
        g.fillEllipse (Rectangle<float> (tr * 2.0f, tr * 2.0f).withCentre (c));
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.30f), c.x, c.y - tr, Colours::transparentWhite, c.x, c.y - tr * 0.15f, false));
        g.fillEllipse (Rectangle<float> (tr * 1.3f, tr * 0.8f).withCentre (c.translated (-tr * 0.12f, -tr * 0.5f)));

        // spun-metal insert: a conical sheen that stays put while the knob turns
        const float mr = tr * 0.5f;
        g.setColour (Colour (0xffa3a7ae));
        g.fillEllipse (Rectangle<float> (mr * 2.0f, mr * 2.0f).withCentre (c));
        for (int i = 0; i < 48; ++i)
        {
            const float a0 = (float) i / 48.0f * MathConstants<float>::twoPi, a1 = a0 + MathConstants<float>::twoPi / 48.0f + 0.01f;
            const float lit = std::cos (2.0f * (a0 - 0.75f));
            Path wedge; wedge.addPieSegment (Rectangle<float> (mr * 2.0f, mr * 2.0f).withCentre (c), a0, a1, 0.0f);
            g.setColour (lit > 0.0f ? Colours::white.withAlpha (lit * 0.55f) : Colours::black.withAlpha (-lit * 0.35f));
            g.fillPath (wedge);
        }
        g.setColour (Colours::black.withAlpha (0.45f));
        g.drawEllipse (Rectangle<float> (mr * 2.0f, mr * 2.0f).withCentre (c), 0.8f);

        // pointer line, with a hairline shadow
        Path ptr; ptr.startNewSubPath (0.0f, -kr * 0.97f); ptr.lineTo (0.0f, -mr * 1.2f);
        ptr.applyTransform (AffineTransform::rotation (angle).translated (c.x, c.y));
        g.setColour (Colours::black.withAlpha (0.6f));
        g.strokePath (ptr, PathStrokeType (2.6f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (0.6f, 0.9f));
        g.setColour (Colour (0xfff4f4f2));
        g.strokePath (ptr, PathStrokeType (2.2f, PathStrokeType::curved, PathStrokeType::rounded));
        return;
    }

    if (style == "clay")
    {
        // sculpted knob: a soft matte cylinder, a small pointer, a fine dotted scale
        const bool lightPanel = (bool) s.getProperties()["lightPanel"];
        const bool lightKnob = s.getProperties()["knobLight"].isVoid() ? lightPanel : (bool) s.getProperties()["knobLight"];
        const float kr = radius * 0.62f;
        const auto ink = lightPanel ? Colour (0xff3a3d43) : Colour (0xffd9dbdf);

        g.setColour (ink.withAlpha (0.55f));
        for (int i = 0; i <= 10; ++i)
        {
            const float a = startAngle + (float) i / 10.0f * (endAngle - startAngle);
            const float rr = radius * 0.90f;
            const float d = i % 5 == 0 ? 2.2f : 1.4f;
            g.fillEllipse (Rectangle<float> (d, d).withCentre ({ c.x + rr * std::sin (a), c.y - rr * std::cos (a) }));
        }

        // optional value arc (EQ page): shows the setting at a glance even over a wide range
        if ((bool) s.getProperties()["arc"])
        {
            const float ar = radius * 0.97f;
            Path track; track.addCentredArc (c.x, c.y, ar, ar, 0.0f, startAngle, endAngle, true);
            g.setColour (ink.withAlpha (0.15f));
            g.strokePath (track, PathStrokeType (2.2f, PathStrokeType::curved, PathStrokeType::rounded));
            const bool bipolar = (bool) s.getProperties()["bipolar"];
            const float from = bipolar ? (startAngle + endAngle) * 0.5f : (bool) s.getProperties()["fromEnd"] ? endAngle : startAngle;
            Path val; val.addCentredArc (c.x, c.y, ar, ar, 0.0f, jmin (from, angle), jmax (from, angle), true);
            g.setColour (accent);
            g.strokePath (val, PathStrokeType (2.6f, PathStrokeType::curved, PathStrokeType::rounded));
        }

        // contact shadow, then the body (lit from above)
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (lightPanel ? 0.35f : 0.6f), c.x, c.y + kr * 0.5f,
                                           Colours::transparentBlack, c.x, c.y + kr * 1.6f, true));
        g.fillEllipse (Rectangle<float> (kr * 2.6f, kr * 2.4f).withCentre (c.translated (0.0f, kr * 0.35f)));
        const auto hi = lightKnob ? Colour (0xfffdfdfe) : Colour (0xff55585e);
        const auto lo = lightKnob ? Colour (0xffbfc2c7) : Colour (0xff17181b);
        g.setGradientFill (ColourGradient (lo, c.x, c.y + kr, hi, c.x, c.y - kr, false));
        g.fillEllipse (Rectangle<float> (kr * 2.0f, kr * 2.0f).withCentre (c.translated (0.0f, 2.0f)));   // side wall
        g.setGradientFill (ColourGradient (hi, c.x - kr * 0.4f, c.y - kr, lo.interpolatedWith (hi, 0.45f), c.x + kr * 0.3f, c.y + kr, false));
        g.fillEllipse (Rectangle<float> (kr * 1.86f, kr * 1.86f).withCentre (c));                            // top face
        g.setColour (Colours::white.withAlpha (lightKnob ? 0.9f : 0.18f));
        g.drawEllipse (Rectangle<float> (kr * 1.86f, kr * 1.86f).withCentre (c).reduced (0.6f), 0.8f);
        g.setColour (Colours::black.withAlpha (lightKnob ? 0.18f : 0.6f));
        g.drawEllipse (Rectangle<float> (kr * 2.0f, kr * 2.0f).withCentre (c.translated (0.0f, 2.0f)), 0.8f);

        // pointer: a small dark wedge near the rim
        Path ptr;
        ptr.addTriangle (0.0f, -kr * 0.82f, -kr * 0.13f, -kr * 0.56f, kr * 0.13f, -kr * 0.56f);
        ptr.applyTransform (AffineTransform::rotation (angle).translated (c.x, c.y));
        g.setColour (lightKnob ? Colour (0xff1b1c20) : Colours::white.withAlpha (0.95f));
        g.fillPath (ptr);
        return;
    }

    // "pedal": compact matte knob with a thin coloured arc
    const float arcR = radius - 2.0f;
    Path value; value.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, angle, true);
    Path track; track.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, endAngle, true);
    g.setColour (Colours::black.withAlpha (0.45f));
    g.strokePath (track, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded));
    g.setColour (accent.withAlpha (0.9f));
    g.strokePath (value, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded));
    const float kr = arcR - 6.0f;
    g.setColour (Colours::black.withAlpha (0.5f));
    g.fillEllipse (c.x - kr + 1.0f, c.y - kr + 3.0f, kr * 2.0f, kr * 2.0f);
    g.setGradientFill (ColourGradient (Colour (0xff2b2c31), c.x, c.y - kr, Colour (0xff0f1013), c.x, c.y + kr, false));
    g.fillEllipse (c.x - kr, c.y - kr, kr * 2.0f, kr * 2.0f);
    Path ptr; ptr.startNewSubPath (0.0f, -kr + 3.0f); ptr.lineTo (0.0f, -kr * 0.3f);
    ptr.applyTransform (AffineTransform::rotation (angle).translated (c.x, c.y));
    g.setColour (Colours::white.withAlpha (0.9f));
    g.strokePath (ptr, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded));
}

void EmberLookAndFeel::drawButtonBackground (juce::Graphics& g, juce::Button& b, const juce::Colour&,
                                             bool highlighted, bool down)
{
    using namespace juce;
    auto r = b.getLocalBounds().toFloat().reduced (1.0f);
    const bool on = b.getToggleState();
    auto& props = b.getProperties();

    if (props["tab"] || props["link"] || props["iconOnly"].toString().isNotEmpty())
        return;   // text / icon only

    if (props["footswitch"])
    {
        const auto c = r.getCentre();
        const float rad = jmin (r.getWidth(), r.getHeight()) * 0.40f;
        // silver footswitch: knurled ring, domed cap with a small emblem (pressed = slightly lower)
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.55f), c.x, c.y + rad * 0.4f, Colours::transparentBlack, c.x, c.y + rad * 1.5f, true));
        g.fillEllipse (Rectangle<float> (rad * 2.6f, rad * 2.4f).withCentre (c.translated (0.0f, rad * 0.3f)));
        g.setGradientFill (ColourGradient (Colour (0xffe9ebee), c.x - rad * 0.6f, c.y - rad, Colour (0xff6c6f75), c.x + rad * 0.6f, c.y + rad, false));
        g.fillEllipse (c.x - rad, c.y - rad, rad * 2.0f, rad * 2.0f);
        g.setColour (Colours::black.withAlpha (0.25f));
        for (int i = 0; i < 36; ++i)   // knurling
        {
            const float a = (float) i / 36.0f * MathConstants<float>::twoPi;
            g.drawLine (c.x + rad * 0.80f * std::sin (a), c.y - rad * 0.80f * std::cos (a), c.x + rad * 0.98f * std::sin (a), c.y - rad * 0.98f * std::cos (a), 0.8f);
        }
        const float ir = rad * (down ? 0.66f : 0.72f);
        const auto cc = c.translated (0.0f, down ? 1.0f : 0.0f);
        g.setGradientFill (ColourGradient (Colour (0xfffafbfc), cc.x - ir * 0.5f, cc.y - ir, Colour (highlighted ? 0xffb7bac0 : 0xffa4a7ad), cc.x + ir * 0.4f, cc.y + ir, false));
        g.fillEllipse (cc.x - ir, cc.y - ir, ir * 2.0f, ir * 2.0f);
        g.setColour (Colours::black.withAlpha (0.3f));
        g.drawEllipse (cc.x - ir, cc.y - ir, ir * 2.0f, ir * 2.0f, 0.8f);
        g.setColour (Colour (0xff3a3c42).withAlpha (0.8f));   // emblem
        g.drawEllipse (Rectangle<float> (ir * 0.7f, ir * 0.7f).withCentre (cc), 1.2f);
        g.fillEllipse (Rectangle<float> (ir * 0.22f, ir * 0.22f).withCentre (cc));
        return;
    }

    if (props["choice"])   // one of a set of options (cab / mic lists): the chosen one lights up
    {
        const auto acc = accentOf (b);
        g.setColour (on ? acc.withAlpha (0.22f) : Colours::white.withAlpha (down ? 0.10f : highlighted ? 0.07f : 0.035f));
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (on ? acc.withAlpha (0.9f) : Colours::white.withAlpha (0.08f));
        g.drawRoundedRectangle (r.reduced (0.5f), 5.0f, on ? 1.4f : 1.0f);
        return;
    }

    const bool danger = props["danger"];
    if (on && danger)
    {
        g.setColour (Palette::danger);
        g.fillRoundedRectangle (r, 4.0f);
        return;
    }
    g.setColour (Colours::white.withAlpha (down ? 0.14f : highlighted ? 0.09f : 0.05f));
    g.fillRoundedRectangle (r, 4.0f);
    g.setColour (Colours::white.withAlpha (0.10f));
    g.drawRoundedRectangle (r, 4.0f, 1.0f);
}

void EmberLookAndFeel::drawButtonText (juce::Graphics& g, juce::TextButton& b, bool highlighted, bool)
{
    using namespace juce;
    auto& props = b.getProperties();
    if (props["footswitch"]) return;
    auto r = b.getLocalBounds().toFloat();

    if (props["tab"])
    {
        const bool on = b.getToggleState();
        const auto col = on ? Colours::white : highlighted ? Colours::white.withAlpha (0.8f) : Colours::white.withAlpha (0.5f);
        const auto icon = props["icon"].toString();
        if (icon.isNotEmpty())
        {
            drawIcon (g, icon, r.withHeight (32.0f).withY (r.getY() + 2.0f), col);
            g.setColour (col.withMultipliedAlpha (0.85f));
            g.setFont (spaced (8.5f, true, 0.25f));
            g.drawText (b.getButtonText(), r.withY (r.getY() + 35.0f).withHeight (12.0f), Justification::centred);
        }
        else
        {
            g.setColour (col);
            g.setFont (spaced (13.0f, on, 0.18f));
            g.drawText (b.getButtonText(), r.withTrimmedBottom (10.0f), Justification::centred);
        }
        if (on)
        {
            g.setColour (Colours::white);
            g.fillEllipse (Rectangle<float> (4.0f, 4.0f).withCentre ({ r.getCentreX(), r.getBottom() - 3.0f }));
        }
        if (props["live"])   // the amp you hear
        {
            g.setColour (accentOf (b));
            g.fillEllipse (r.getCentreX() + 18.0f, r.getY() + 4.0f, 6.0f, 6.0f);
        }
        return;
    }
    if (props["iconOnly"].toString().isNotEmpty())
    {
        drawIcon (g, props["iconOnly"].toString(), r.reduced (3.0f),
                  Colours::white.withAlpha (! b.isEnabled() ? 0.25f : highlighted ? 1.0f : 0.75f));
        return;
    }

    const bool on = b.getToggleState();
    g.setColour (props["danger"] && on ? Colours::white
                                       : props["link"] ? (highlighted ? Colours::white : Palette::text.withAlpha (b.isEnabled() ? 0.85f : 0.3f))
                                                       : Palette::text.withAlpha (b.isEnabled() ? 0.9f : 0.3f));
    g.setFont (spaced (12.5f, true, 0.08f));
    g.drawText (b.getButtonText(), r, Justification::centred);
}

void EmberLookAndFeel::drawToggleButton (juce::Graphics& g, juce::ToggleButton& b, bool highlighted, bool)
{
    using namespace juce;
    auto r = b.getLocalBounds().toFloat();
    if (b.getProperties()["batToggle"])
    {
        // a chrome bat-lever toggle on a hex nut: lever up = on
        const bool on = b.getToggleState();
        const auto ink = (bool) b.getProperties()["darkText"] ? Colour (0xff1a1b1f) : Colour (0xffdedfe3);
        const auto c = Point<float> (r.getX() + 22.0f, r.getCentreY());
        g.setFont (engraved (9.0f, 0.3f));
        g.setColour (ink.withAlpha (on ? 0.95f : 0.5f));
        g.drawText ("ON", Rectangle<float> (40.0f, 12.0f).withPosition (c.x + 20.0f, c.y - 22.0f), Justification::centredLeft);
        g.setColour (ink.withAlpha (on ? 0.5f : 0.95f));
        g.drawText ("OFF", Rectangle<float> (40.0f, 12.0f).withPosition (c.x + 20.0f, c.y + 10.0f), Justification::centredLeft);

        Path hex;
        for (int i = 0; i < 6; ++i)
        {
            const float a = MathConstants<float>::pi / 6.0f + (float) i * MathConstants<float>::pi / 3.0f;
            const auto pt = c + Point<float> (11.0f * std::cos (a), 11.0f * std::sin (a));
            if (i == 0) hex.startNewSubPath (pt); else hex.lineTo (pt);
        }
        hex.closeSubPath();
        g.setColour (Colours::black.withAlpha (0.4f));
        g.fillPath (hex, AffineTransform::translation (1.0f, 2.0f));
        g.setGradientFill (ColourGradient (Colour (0xfff2f3f5), c.x - 8.0f, c.y - 10.0f, Colour (0xff5a5e65), c.x + 8.0f, c.y + 10.0f, false));
        g.fillPath (hex);
        g.setColour (Colours::black.withAlpha (0.35f));
        g.strokePath (hex, PathStrokeType (0.8f));
        g.setGradientFill (ColourGradient (Colour (0xff2a2c30), c.x, c.y - 6.0f, Colour (0xff050506), c.x, c.y + 6.0f, false));
        g.fillEllipse (Rectangle<float> (12.0f, 12.0f).withCentre (c));

        // the lever, foreshortened toward its tip
        const float dir = on ? -1.0f : 1.0f;
        Path lever;
        lever.startNewSubPath (c.x - 3.0f, c.y);
        lever.lineTo (c.x - 4.5f, c.y + dir * 22.0f);
        lever.lineTo (c.x + 4.5f, c.y + dir * 22.0f);
        lever.lineTo (c.x + 3.0f, c.y);
        lever.closeSubPath();
        lever.addEllipse (Rectangle<float> (10.0f, 7.0f).withCentre ({ c.x, c.y + dir * 22.0f }));
        g.setColour (Colours::black.withAlpha (0.45f));
        g.fillPath (lever, AffineTransform::translation (2.0f, 3.0f));
        g.setGradientFill (ColourGradient (Colour (0xffffffff), c.x - 4.0f, c.y, Colour (0xff767a81), c.x + 4.5f, c.y, false));
        g.fillPath (lever);
        if (highlighted)
        {
            g.setColour (Colours::white.withAlpha (0.15f));
            g.fillEllipse (Rectangle<float> (30.0f, 30.0f).withCentre (c));
        }
        return;
    }
    if (b.getProperties()["vswitch"])
    {
        // a vertical flip switch with a label beside each end
        const bool on = b.getToggleState();
        const bool knobTop = (bool) b.getProperties()["onIsTop"] ? on : ! on;
        auto slot = Rectangle<float> (20.0f, jmin (44.0f, r.getHeight() - 4.0f)).withPosition (r.getX() + 2.0f, r.getCentreY() - jmin (22.0f, r.getHeight() * 0.5f - 2.0f));
        const auto ink = (bool) b.getProperties()["darkText"] ? Colour (0xff24262b) : Colours::white;
        g.setColour (Colours::black.withAlpha (0.45f));
        g.fillRoundedRectangle (slot, 10.0f);
        g.setColour (ink.withAlpha (highlighted ? 0.6f : 0.4f));
        g.drawRoundedRectangle (slot.reduced (0.5f), 10.0f, 1.3f);
        const auto k = Rectangle<float> (14.0f, 14.0f).withCentre ({ slot.getCentreX(), knobTop ? slot.getY() + 10.0f : slot.getBottom() - 10.0f });
        g.setColour (Colours::white.withAlpha (0.9f));
        g.fillEllipse (k);
        g.setFont (spaced (10.5f, true, 0.12f));
        auto labels = r.withTrimmedLeft (30.0f);
        g.setColour (ink.withAlpha (knobTop ? 0.95f : 0.4f));
        g.drawText (b.getProperties()["topText"].toString(), labels.withHeight (r.getHeight() * 0.5f), Justification::centredLeft);
        g.setColour (ink.withAlpha (knobTop ? 0.4f : 0.95f));
        g.drawText (b.getProperties()["bottomText"].toString(), labels.withTrimmedTop (r.getHeight() * 0.5f), Justification::centredLeft);
        return;
    }
    const bool on = b.getToggleState();
    const auto accent = accentOf (b, Colours::white);
    const auto textCol = b.getProperties()["textColour"].isVoid() ? Palette::text
                                                                 : Colour ((uint32) (int64) b.getProperties()["textColour"]);

    // label, then a pill switch on the right
    auto pill = r.removeFromRight (34.0f).withSizeKeepingCentre (32.0f, 17.0f);
    g.setColour (textCol.withAlpha (on ? 1.0f : 0.75f));
    g.setFont (spaced (13.0f, true, 0.10f));
    g.drawText (b.getButtonText(), r.withTrimmedRight (6.0f), Justification::centredRight);

    g.setColour (on ? accent.withAlpha (0.95f) : Colours::transparentBlack);
    g.fillRoundedRectangle (pill, 8.5f);
    g.setColour (on ? accent : textCol.withAlpha (highlighted ? 0.8f : 0.55f));
    g.drawRoundedRectangle (pill.reduced (0.5f), 8.5f, 1.4f);
    const float d = 11.0f;
    const auto knob = Rectangle<float> (d, d).withCentre ({ on ? pill.getRight() - 8.5f : pill.getX() + 8.5f, pill.getCentreY() });
    g.setColour (on ? Colour (0xff101114) : textCol.withAlpha (0.8f));
    g.fillEllipse (knob);
}

void EmberLookAndFeel::drawComboBox (juce::Graphics& g, int width, int height, bool, int, int, int, int, juce::ComboBox& box)
{
    using namespace juce;
    auto r = Rectangle<float> (0.0f, 0.0f, (float) width, (float) height);
    g.setColour (box.findColour (ComboBox::backgroundColourId));
    g.fillRoundedRectangle (r, 6.0f);
    g.setColour (Colours::white.withAlpha (box.isMouseOver (true) ? 0.14f : 0.06f));
    g.drawRoundedRectangle (r.reduced (0.5f), 6.0f, 1.0f);
    // thin chevron
    const float cx = (float) width - 18.0f, cy = (float) height * 0.5f;
    Path p; p.startNewSubPath (cx - 5.0f, cy - 2.5f); p.lineTo (cx, cy + 2.5f); p.lineTo (cx + 5.0f, cy - 2.5f);
    g.setColour (Palette::muted);
    g.strokePath (p, PathStrokeType (1.5f, PathStrokeType::curved, PathStrokeType::rounded));
}

juce::Font EmberLookAndFeel::getComboBoxFont (juce::ComboBox& box)
{
    return juce::Font (juce::FontOptions (juce::jmin (17.0f, (float) box.getHeight() * 0.45f), juce::Font::bold));
}

void EmberLookAndFeel::positionComboBoxText (juce::ComboBox& box, juce::Label& label)
{
    label.setBounds (14, 1, box.getWidth() - 40, box.getHeight() - 2);
    label.setFont (getComboBoxFont (box));
}

juce::Label* EmberLookAndFeel::createSliderTextBox (juce::Slider& slider)
{
    auto* l = new ValueLabel();
    l->setJustificationType (juce::Justification::centred);
    l->setKeyboardType (juce::TextInputTarget::decimalKeyboard);
    l->setFont (juce::FontOptions (12.5f, juce::Font::bold));
    l->setColour (juce::Label::textColourId, slider.findColour (juce::Slider::textBoxTextColourId));
    l->setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
    l->setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
    l->setColour (juce::TextEditor::textColourId, Palette::text);
    l->setColour (juce::TextEditor::backgroundColourId, Palette::bg);
    l->setColour (juce::TextEditor::outlineColourId, Palette::accent);
    l->setColour (juce::TextEditor::highlightColourId, Palette::accent.withAlpha (0.55f));
    return l;
}

void ValueLabel::editorShown (juce::TextEditor* ed)
{
    juce::Label::editorShown (ed);
    ed->selectAll();
}

void ValueLabel::mouseDoubleClick (const juce::MouseEvent& e)
{
    // open the editor only once the double-click is complete, so no click lands inside it
    if (isEnabled() && ! e.mods.isPopupMenu() && ! isBeingEdited())
        showEditor();
}

void ValueLabel::mouseUp (const juce::MouseEvent&)
{
    // single click does nothing (no editing): double-click edits
}

//==============================================================================
Knob::Knob (juce::AudioProcessorValueTreeState& state, const juce::String& paramId, const juce::String& title,
            juce::Colour accent, const juce::String& style, juce::Colour textColour, float titleSize)
{
    slider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
    slider.setColour (juce::Slider::textBoxTextColourId, textColour);
    slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 80, 18);
    slider.setRotaryParameters (juce::MathConstants<float>::pi * 1.2f, juce::MathConstants<float>::pi * 2.8f, true);
    slider.setDoubleClickReturnValue (true, state.getParameterRange (paramId).convertFrom0to1 (
                                                state.getParameter (paramId)->getDefaultValue()));
    slider.getProperties().set ("style", style);
    slider.getProperties().set ("lightPanel", textColour.getPerceivedBrightness() < 0.5f);
    setAccent (slider, accent);
    addAndMakeVisible (slider);

    label.setText (title.toUpperCase(), juce::dontSendNotification);
    label.setJustificationType (juce::Justification::centred);
    const bool panelStyle = style == "chrome" || style == "black" || style == "clay" || style == "amp";
    label.setFont (panelStyle ? spaced (titleSize - 1.0f, false, 0.35f) : spaced (titleSize, true, 0.10f));
    label.setColour (juce::Label::textColourId, panelStyle ? textColour.withAlpha (0.85f) : textColour);
    addAndMakeVisible (label);

    attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (state, paramId, slider);
}

void Knob::resized()
{
    auto r = getLocalBounds();
    label.setBounds (r.removeFromTop (20));
    slider.setBounds (r);
}

//==============================================================================
void TunerDisplay::setFrequency (float hz)
{
    if (hz > 0.0f)
    {
        const float midi = 69.0f + 12.0f * std::log2 (hz / 440.0f);
        const float cents = (midi - std::round (midi)) * 100.0f;
        if (freq <= 0.0f || std::round (midi) != std::round (69.0f + 12.0f * std::log2 (freq / 440.0f)))
            smoothedCents = cents;
        else
            smoothedCents += 0.35f * (cents - smoothedCents);
        freq = hz;
        holdFrames = 12;
    }
    else if (holdFrames > 0 && --holdFrames == 0)
    {
        freq = -1.0f;
    }
    repaint();
}

void TunerDisplay::paint (juce::Graphics& g)
{
    using namespace juce;
    auto r = getLocalBounds().toFloat();
    const bool active = freq > 0.0f;
    const bool inTune = active && std::abs (smoothedCents) < 3.0f;

    g.setColour (Palette::muted);
    g.setFont (spaced (12.0f, true, 0.15f));
    g.drawText ("TUNER", r.removeFromLeft (58.0f), Justification::centredLeft);

    String note = "--";
    if (active)
        note = MidiMessage::getMidiNoteName (roundToInt (69.0f + 12.0f * std::log2 (freq / 440.0f)), true, true, 4);
    g.setColour (! active ? Palette::muted : inTune ? Palette::good : Palette::text);
    g.setFont (FontOptions (15.0f, Font::bold));
    g.drawText (note, r.removeFromLeft (40.0f), Justification::centred);

    auto scale = r.reduced (6.0f, 0.0f);
    const float midY = scale.getCentreY();
    g.setColour (Colours::white.withAlpha (0.12f));
    g.drawHorizontalLine ((int) midY, scale.getX(), scale.getRight());
    for (int c = -50; c <= 50; c += 25)
    {
        const float px = scale.getX() + scale.getWidth() * (float) (c + 50) / 100.0f;
        g.setColour (c == 0 ? Colours::white.withAlpha (0.7f) : Colours::white.withAlpha (0.2f));
        g.drawVerticalLine ((int) px, midY - (c == 0 ? 6.0f : 3.0f), midY + (c == 0 ? 6.0f : 3.0f));
    }
    if (active)
    {
        const float px = scale.getX() + scale.getWidth() * (jlimit (-50.0f, 50.0f, smoothedCents) + 50.0f) / 100.0f;
        g.setColour (inTune ? Palette::good : Palette::accent);
        g.fillRoundedRectangle (px - 2.0f, midY - 7.0f, 4.0f, 14.0f, 2.0f);
    }
}

//==============================================================================
void LevelMeter::push (float peak)
{
    level = juce::jmax (peak, level * 0.85f);
    repaint();
}

void LevelMeter::paint (juce::Graphics& g)
{
    using namespace juce;
    auto bar = getLocalBounds().toFloat();
    g.setColour (Colours::white.withAlpha (0.08f));
    g.fillRoundedRectangle (bar, 2.0f);
    const float db = Decibels::gainToDecibels (level, -60.0f);
    const float frac = jlimit (0.0f, 1.0f, (db + 60.0f) / 60.0f);
    g.setColour (db > -1.0f ? Palette::danger : db > -9.0f ? Palette::hot : Colours::white.withAlpha (0.85f));
    g.fillRoundedRectangle (bar.withTop (bar.getBottom() - bar.getHeight() * frac), 2.0f);
}

//==============================================================================
AmpPage::Theme AmpPage::themeFor (int amp)
{
    // chassisTop/Bottom = the tolex, grille = behind the mesh, grilleLine = the mesh metal,
    // panelTop/Bottom = the faceplate, text = printed labels
    using juce::Colour;
    switch (amp)
    {
        case 0:  return { Colour (0xff26272b), Colour (0xff0e0e10), Colour (0xff17181c), Colour (0xffaab0b8),
                          Colour (0xffe4e6e9), Colour (0xffa3a7ae), Colour (0xff1a1c20), true };    // Clean: brushed silver
        case 1:  return { Colour (0xff27241f), Colour (0xff0f0e0c), Colour (0xff1a1713), Colour (0xffa08c66),
                          Colour (0xffd9b979), Colour (0xff9c7a3c), Colour (0xff24190c), true };    // Crunch: brushed gold
        case 2:  return { Colour (0xff222226), Colour (0xff0b0b0d), Colour (0xff1a1215), Colour (0xff6c6f78),
                          Colour (0xff232327), Colour (0xff131316), Colour (0xffdedfe3), false };   // Distortion: black anodised
        default: return { Colour (0xff252328), Colour (0xff0e0d10), Colour (0xff17151a), Colour (0xffa69c8a),
                          Colour (0xffe2d7c0), Colour (0xffab9c7c), Colour (0xff261f15), true };    // Solo: champagne
    }
}

AmpPage::AmpPage (EmberAmpEditor& o, EmberAmpProcessor& p, int a)
    : owner (o), proc (p), amp (a), accent (EmberAmpEditor::ampAccent (a)), theme (themeFor (a))
{
    const juce::String knobStyle = "amp";
    std::vector<std::pair<const char*, const char*>> list;
    if (amp != EmberAmpProcessor::clean) list.push_back ({ "drive", "Drive" });
    for (auto kv : { std::pair<const char*, const char*> { "gain", "Gain" }, { "bass", "Bass" }, { "mid", "Middle" }, { "treble", "Treble" },
                     { "presence", "Presence" }, { "sustain", "Sustain" }, { "volume", "Volume" } })
        list.push_back (kv);
    for (auto& [id, title] : list)
        addAndMakeVisible (knobs.add (new Knob (p.apvts, EmberAmpProcessor::ampParamID (a, id), title, accent, knobStyle, theme.text, 11.5f)));

    setAccent (cabButton, accent);
    addAndMakeVisible (cabButton);
    cabAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, EmberAmpProcessor::ampParamID (a, "cab"), cabButton);

    for (auto* b : { &loadIRButton, &clearIRButton }) addAndMakeVisible (b);
    loadIRButton.onClick  = [this] { chooseIR(); };
    clearIRButton.onClick = [this] { proc.clearIR (amp); refresh(); };

    irLabel.setFont (spaced (12.5f, false, 0.05f));
    irLabel.setJustificationType (juce::Justification::centredLeft);
    irLabel.setMinimumHorizontalScale (0.7f);
    addAndMakeVisible (irLabel);

    logo = juce::ImageCache::getFromMemory (BinaryData::logo_png, BinaryData::logo_pngSize);

    cabSummary.setFont (spaced (11.5f, true, 0.18f));
    cabSummary.setColour (juce::Label::textColourId, Palette::text.withAlpha (0.85f));
    cabSummary.setMinimumHorizontalScale (0.7f);
    addAndMakeVisible (cabSummary);
    editCabButton.setTooltip ("Choose the cabinet and microphone, and place the mic");
    editCabButton.onClick = [this] { owner.showPage (EmberAmpEditor::cabPageIndex); };
    addAndMakeVisible (editCabButton);
    refresh();
}

void AmpPage::chooseIR()
{
    auto start = proc.getIRFile (amp).existsAsFile() ? proc.getIRFile (amp).getParentDirectory()
                                                     : juce::File::getSpecialLocation (juce::File::userHomeDirectory);
    fileChooser = std::make_unique<juce::FileChooser> ("Load an impulse response for the " + EmberAmpProcessor::ampName (amp) + " amp",
                                                       start, "*.wav;*.aif;*.aiff;*.flac");
    juce::Component::SafePointer<AmpPage> safe (this);
    fileChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [safe] (const juce::FileChooser& fc)
                              {
                                  if (safe == nullptr) return;
                                  if (fc.getResult().existsAsFile())
                                      safe->proc.loadIR (safe->amp, fc.getResult());
                                  safe->refresh();
                              });
}

void AmpPage::refresh()
{
    const bool ir = proc.hasIR (amp);
    irLabel.setText (ir ? "IR  " + proc.getIRFile (amp).getFileNameWithoutExtension() : juce::String ("NO IR LOADED"),
                     juce::dontSendNotification);
    {
        auto raw = [this] (const char* id) { return proc.apvts.getRawParameterValue (EmberAmpProcessor::ampParamID (amp, id))->load(); };
        const auto text = ir ? juce::String ("CUSTOM IR")
                             : EmberAmpProcessor::cabNames()[juce::roundToInt (raw ("cabModel"))].toUpperCase() + "   /   "
                               + EmberAmpProcessor::micNames()[juce::roundToInt (raw ("mic"))].toUpperCase() + "   /   "
                               + proc.apvts.getParameter (EmberAmpProcessor::ampParamID (amp, "micPos"))->getCurrentValueAsText().toUpperCase() + "   /   "
                               + proc.apvts.getParameter (EmberAmpProcessor::ampParamID (amp, "micDist"))->getCurrentValueAsText().toUpperCase()
                               + (raw ("mic2On") > 0.5f && EmberAmpProcessor::speakersInCab (juce::roundToInt (raw ("cabModel"))) == 4
                                      ? "   +   " + EmberAmpProcessor::micNames()[juce::roundToInt (raw ("mic2"))].toUpperCase() : juce::String())
                               + (raw ("roomLevel") > -59.9f ? juce::String ("   +   ROOM") : juce::String());
        if (cabSummary.getText() != text)
            cabSummary.setText (text, juce::dontSendNotification);
    }
    irLabel.setColour (juce::Label::textColourId, ir ? accent : Palette::muted.withAlpha (0.7f));
    clearIRButton.setEnabled (ir);

    const bool active = proc.getSelectedAmp() == amp;
    const bool cabOn = cabButton.getToggleState();
    if (active != shownActive || cabOn != shownCab) { shownActive = active; shownCab = cabOn; repaint(); }
}

void AmpPage::paint (juce::Graphics& g)
{
    const float scale = juce::Component::getApproximateScaleFactorForComponent (this);
    const int w = juce::jmax (1, juce::roundToInt ((float) getWidth() * scale));
    const int hh = juce::jmax (1, juce::roundToInt ((float) getHeight() * scale));
    if (cache.getWidth() != w || cache.getHeight() != hh || cacheActive != shownActive || cacheCab != shownCab)
    {
        cache = juce::Image (juce::Image::ARGB, w, hh, true);
        juce::Graphics cg (cache);
        cg.addTransform (juce::AffineTransform::scale (scale));
        drawAmp (cg);
        cacheActive = shownActive;
        cacheCab = shownCab;
    }
    g.drawImage (cache, getLocalBounds().toFloat());
}

void AmpPage::drawAmp (juce::Graphics& g)
{
    using namespace juce;
    const auto h = head.toFloat();
    const bool light = theme.lightPanel;
    const auto ink = theme.text;
    const auto metal = theme.grilleLine;

    // ---- the cabinet the head sits on: a tolex top edge, then dark grille cloth
    const auto ct = cabTop.toFloat();
    {
        g.saveState();
        g.reduceClipRegion (cabTop);
        Path cab; cab.addRoundedRectangle (ct.withHeight (ct.getHeight() + 40.0f), 14.0f);   // runs off the bottom
        g.setGradientFill (ColourGradient (Colour (0xff2a2b30), ct.getX(), ct.getY(), Colour (0xff111215), ct.getX(), ct.getY() + 30.0f, false));
        g.fillPath (cab);
        fillTextured (g, cab, leatherTexture());
        g.setColour (Colours::white.withAlpha (0.14f));
        g.drawHorizontalLine ((int) ct.getY() + 1, ct.getX() + 14.0f, ct.getRight() - 14.0f);

        const auto cloth = ct.reduced (24.0f, 0.0f).withTrimmedTop (16.0f);
        Path cl; cl.addRectangle (cloth);
        g.setColour (Colour (0xff0e0e11));
        g.fillPath (cl);
        fillTextured (g, cl, clothTexture(), 0.9f);
        for (int i = 0; i < 2; ++i)   // speakers showing faintly through the cloth
        {
            const float cx = cloth.getX() + cloth.getWidth() * (0.25f + 0.5f * (float) i), rr = cloth.getWidth() * 0.2f;
            const auto cc = Point<float> (cx, cloth.getBottom() + rr * 0.72f);
            g.setColour (Colours::black.withAlpha (0.35f));
            g.fillEllipse (Rectangle<float> (rr * 2.0f, rr * 2.0f).withCentre (cc));
            g.setColour (Colours::white.withAlpha (shownCab ? 0.07f : 0.03f));
            g.drawEllipse (Rectangle<float> (rr * 2.0f, rr * 2.0f).withCentre (cc), 1.2f);
        }
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.7f), cloth.getX(), cloth.getY(), Colours::transparentBlack, cloth.getX(), cloth.getY() + 16.0f, false));
        g.fillRect (cloth.withHeight (16.0f));
        g.restoreState();
    }

    const float R = 12.0f;
    Path box; box.addRoundedRectangle (h, R);

    // ---- shadow, rubber feet, handle
    DropShadow (Colours::black.withAlpha (0.75f), 34, { 0, 16 }).drawForPath (g, box);
    for (float fx : { h.getX() + 46.0f, h.getRight() - 46.0f - 74.0f })
    {
        const auto foot = Rectangle<float> (fx, h.getBottom() - 6.0f, 74.0f, 20.0f);
        g.setGradientFill (ColourGradient (Colour (0xff2c2d32), foot.getX(), foot.getY(), Colour (0xff0a0a0c), foot.getX(), foot.getBottom(), false));
        g.fillRoundedRectangle (foot, 5.0f);
        g.setColour (Colours::white.withAlpha (0.08f));
        g.drawHorizontalLine ((int) foot.getBottom() - 6, foot.getX() + 6.0f, foot.getRight() - 6.0f);
    }
    {
        const float hw = jmin (130.0f, h.getWidth() * 0.12f), top = h.getY() - 20.0f;
        Path strap;
        strap.startNewSubPath (h.getCentreX() - hw, h.getY() - 4.0f);
        strap.cubicTo (h.getCentreX() - hw * 0.8f, top, h.getCentreX() + hw * 0.8f, top, h.getCentreX() + hw, h.getY() - 4.0f);
        g.setColour (Colours::black.withAlpha (0.5f));
        g.strokePath (strap, PathStrokeType (9.0f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (0.0f, 3.0f));
        g.setColour (Colour (0xff17181b));
        g.strokePath (strap, PathStrokeType (8.0f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour (Colours::white.withAlpha (0.16f));
        g.strokePath (strap, PathStrokeType (1.2f), AffineTransform::translation (0.0f, -2.5f));
        for (float sx : { -1.0f, 1.0f })
        {
            const auto capR = Rectangle<float> (40.0f, 13.0f).withCentre ({ h.getCentreX() + sx * hw, h.getY() - 3.0f });
            g.setGradientFill (ColourGradient (Colour (0xffe6e8eb), capR.getX(), capR.getY(), Colour (0xff6c7077), capR.getX(), capR.getBottom(), false));
            g.fillRoundedRectangle (capR, 3.0f);
            g.setColour (Colours::black.withAlpha (0.4f));
            g.drawRoundedRectangle (capR, 3.0f, 0.8f);
        }
    }

    // ---- the tolex box
    g.setGradientFill (ColourGradient (theme.chassisTop, h.getX(), h.getY(), theme.chassisBottom, h.getX(), h.getBottom(), false));
    g.fillPath (box);
    fillTextured (g, box, leatherTexture());
    {
        // one soft key light from above: the top of the box catches it, the bottom and ends fall off
        g.saveState();
        g.reduceClipRegion (box);
        ColourGradient key (Colours::white.withAlpha (0.07f), h.getCentreX(), h.getY(), Colours::black.withAlpha (0.35f), h.getCentreX(), h.getBottom(), false);
        g.setGradientFill (key);
        g.fillRect (h);
        ColourGradient ends (Colours::black.withAlpha (0.35f), h.getX(), h.getCentreY(), Colours::black.withAlpha (0.35f), h.getRight(), h.getCentreY(), false);
        ends.addColour (0.12, Colours::transparentBlack);
        ends.addColour (0.88, Colours::transparentBlack);
        g.setGradientFill (ends);
        g.fillRect (h);
        g.restoreState();
    }
    g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.22f), h.getCentreX(), h.getY(), Colours::transparentWhite, h.getCentreX(), h.getY() + 6.0f, false));
    g.strokePath (box, PathStrokeType (1.6f));
    {
        Path pipe; pipe.addRoundedRectangle (h.reduced (10.0f), R - 5.0f);
        g.setColour (Colours::black.withAlpha (0.6f));
        g.strokePath (pipe, PathStrokeType (1.6f), AffineTransform::translation (0.0f, 1.2f));
        g.setColour (metal.withAlpha (0.55f));
        g.strokePath (pipe, PathStrokeType (1.2f));
    }
    // metal corner protectors
    for (auto [cx, cy, dx, dy] : { std::tuple<float, float, float, float> { h.getX(), h.getY(), 1.0f, 1.0f }, { h.getRight(), h.getY(), -1.0f, 1.0f },
                                   { h.getX(), h.getBottom(), 1.0f, -1.0f }, { h.getRight(), h.getBottom(), -1.0f, -1.0f } })
    {
        const auto cr = Rectangle<float> (cx - (dx < 0 ? 26.0f : 3.0f), cy - (dy < 0 ? 26.0f : 3.0f), 29.0f, 29.0f);
        g.setColour (Colours::black.withAlpha (0.5f));
        g.fillRoundedRectangle (cr.translated (0.0f, 2.0f), 8.0f);
        g.setGradientFill (ColourGradient (Colour (0xff5a5d64), cr.getX(), cr.getY(), Colour (0xff151619), cr.getRight(), cr.getBottom(), false));
        g.fillRoundedRectangle (cr, 8.0f);
        g.setColour (Colours::white.withAlpha (0.22f));
        g.drawRoundedRectangle (cr.reduced (0.6f), 8.0f, 0.8f);
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.45f), cr.getX() + 7.0f, cr.getY() + 5.0f,
                                           Colours::transparentWhite, cr.getX() + 16.0f, cr.getY() + 12.0f, true));
        g.fillRoundedRectangle (cr.reduced (2.0f), 6.0f);
        const auto rv = cr.getCentre().translated (dx * 4.0f, dy * 4.0f);
        g.setGradientFill (ColourGradient (Colour (0xffc9ccd1), rv.x - 2.0f, rv.y - 2.0f, Colour (0xff4a4d53), rv.x + 2.0f, rv.y + 2.0f, false));
        g.fillEllipse (Rectangle<float> (5.0f, 5.0f).withCentre (rv));
    }

    // ---- the opening: grille above, faceplate below
    const auto face = grille.getUnion (panel).toFloat();
    g.setColour (Colours::black.withAlpha (0.85f));
    g.fillRoundedRectangle (face.expanded (3.0f), 4.0f);

    const auto gr = grille.toFloat();
    const auto ec = gr.getCentre();
    const float glow = shownActive ? 1.0f : 0.35f;
    g.saveState();
    g.reduceClipRegion (grille);
    {
        ColourGradient inside (theme.grille.brighter (0.25f), ec.x, ec.y, theme.grille.darker (0.8f), gr.getRight(), gr.getBottom(), true);
        g.setGradientFill (inside);
        g.fillRect (gr);

        // valves glowing behind the mesh
        for (int i = 0; i < 6; ++i)
        {
            const float tx = gr.getX() + gr.getWidth() * (0.10f + 0.16f * (float) i);
            const auto tube = Rectangle<float> (26.0f, gr.getHeight() * 0.5f).withCentre ({ tx, gr.getY() + gr.getHeight() * 0.58f });
            g.setGradientFill (ColourGradient (accent.withAlpha (0.42f * glow), tube.getCentreX(), tube.getBottom() - 12.0f,
                                               accent.withAlpha (0.0f), tube.getCentreX() + 46.0f, tube.getBottom() - 12.0f, true));
            g.fillEllipse (tube.expanded (40.0f, 10.0f));
            g.setColour (Colours::white.withAlpha (0.05f));
            g.fillRoundedRectangle (tube, 12.0f);
            g.setColour (Colours::white.withAlpha (0.10f));
            g.drawRoundedRectangle (tube, 12.0f, 1.0f);
            g.setColour (accent.withAlpha (0.75f * glow).brighter (0.6f));
            g.fillRoundedRectangle (Rectangle<float> (6.0f, 10.0f).withCentre ({ tube.getCentreX(), tube.getBottom() - 16.0f }), 2.0f);
        }

        // expanded-metal mesh: a lattice of diamonds with lit upper strands
        Path mesh;
        const float cw = 28.0f, ch = 15.0f;
        int row = 0;
        for (float y = gr.getY() - ch; y < gr.getBottom() + ch; y += ch * 0.5f, ++row)
            for (float x = gr.getX() - cw + ((row % 2) ? cw * 0.5f : 0.0f); x < gr.getRight() + cw; x += cw)
            {
                mesh.startNewSubPath (x, y - ch * 0.5f);
                mesh.lineTo (x + cw * 0.5f, y);
                mesh.lineTo (x, y + ch * 0.5f);
                mesh.lineTo (x - cw * 0.5f, y);
                mesh.closeSubPath();
            }
        g.setColour (Colours::black.withAlpha (0.55f));
        g.strokePath (mesh, PathStrokeType (3.6f), AffineTransform::translation (0.0f, 1.6f));
        g.setColour (metal.darker (0.6f));
        g.strokePath (mesh, PathStrokeType (3.0f));
        g.setColour (metal.withAlpha (0.8f));
        g.strokePath (mesh, PathStrokeType (1.0f), AffineTransform::translation (0.0f, -0.9f));

        ColourGradient meshLight (Colours::white.withAlpha (0.06f), gr.getX(), gr.getY(), Colours::black.withAlpha (0.45f), gr.getX(), gr.getBottom(), false);
        g.setGradientFill (meshLight);
        g.fillRect (gr);
        ColourGradient sheen (Colours::transparentWhite, gr.getX(), gr.getY(), Colours::transparentWhite, gr.getRight(), gr.getBottom(), false);
        sheen.addColour (0.42, Colours::white.withAlpha (0.07f));
        sheen.addColour (0.5, Colours::white.withAlpha (0.0f));
        g.setGradientFill (sheen);
        g.fillRect (gr);

        // the opening's inner shadow
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.75f), gr.getX(), gr.getY(), Colours::transparentBlack, gr.getX(), gr.getY() + 22.0f, false));
        g.fillRect (gr.withHeight (22.0f));
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.5f), gr.getX(), gr.getY(), Colours::transparentBlack, gr.getX() + 18.0f, gr.getY(), false));
        g.fillRect (gr.withWidth (18.0f));
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.5f), gr.getRight(), gr.getY(), Colours::transparentBlack, gr.getRight() - 18.0f, gr.getY(), false));
        g.fillRect (gr.withLeft (gr.getRight() - 18.0f));
    }
    g.restoreState();

    // ---- the faceplate
    const auto pn = panel.toFloat();
    fillBrushed (g, pn, theme.panelTop, theme.panelBottom, light ? 0.045f : 0.02f);
    g.setColour (Colours::black.withAlpha (0.6f));
    g.drawHorizontalLine ((int) pn.getY(), pn.getX(), pn.getRight());
    g.setColour (Colours::white.withAlpha (light ? 0.75f : 0.10f));
    g.drawHorizontalLine ((int) pn.getY() + 1, pn.getX(), pn.getRight());
    g.setColour (Colours::black.withAlpha (0.35f));
    g.drawHorizontalLine ((int) pn.getBottom() - 1, pn.getX(), pn.getRight());
    g.setGradientFill (ColourGradient (Colours::white.withAlpha (light ? 0.10f : 0.03f), pn.getX(), pn.getY(), Colours::black.withAlpha (light ? 0.14f : 0.25f), pn.getX(), pn.getBottom(), false));
    g.fillRect (pn);
    for (auto sp : { pn.getTopLeft().translated (12.0f, 12.0f), pn.getTopRight().translated (-12.0f, 12.0f),
                     pn.getBottomLeft().translated (12.0f, -12.0f), pn.getBottomRight().translated (-12.0f, -12.0f) })
    {
        g.setColour (Colours::black.withAlpha (0.35f));
        g.fillEllipse (Rectangle<float> (8.0f, 8.0f).withCentre (sp.translated (0.0f, 0.8f)));
        g.setGradientFill (ColourGradient (Colour (0xffe4e6e9), sp.x - 3.0f, sp.y - 3.0f, Colour (0xff6f737a), sp.x + 3.0f, sp.y + 3.0f, false));
        g.fillEllipse (Rectangle<float> (7.0f, 7.0f).withCentre (sp));
        g.setColour (Colours::black.withAlpha (0.55f));
        g.drawLine (sp.x - 2.2f, sp.y + 1.0f, sp.x + 2.2f, sp.y - 1.0f, 0.9f);
        g.drawLine (sp.x - 1.0f, sp.y - 2.2f, sp.x + 1.0f, sp.y + 2.2f, 0.9f);
    }

    // input jack with a cable running down off the amp
    const auto jack = Point<float> (pn.getX() + 58.0f, pn.getCentreY() + 8.0f);
    {
        Path cable;
        cable.startNewSubPath (jack.translated (0.0f, 14.0f));
        cable.cubicTo (jack.translated (0.0f, 60.0f), jack.translated (-6.0f, (float) cabTop.getY() - jack.y + 40.0f),
                       jack.translated (-60.0f, (float) cabTop.getY() - jack.y + 70.0f));
        g.setColour (Colours::black.withAlpha (0.45f));
        g.strokePath (cable, PathStrokeType (11.0f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (3.0f, 4.0f));
        g.setColour (Colour (0xff0d0d0f));
        g.strokePath (cable, PathStrokeType (10.0f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour (Colours::white.withAlpha (0.14f));
        g.strokePath (cable, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (-2.5f, 0.0f));
        // chrome nut, then the plug
        g.setGradientFill (ColourGradient (Colour (0xfff0f1f3), jack.x - 12.0f, jack.y - 12.0f, Colour (0xff5d6067), jack.x + 12.0f, jack.y + 12.0f, false));
        g.fillEllipse (Rectangle<float> (26.0f, 26.0f).withCentre (jack));
        g.setColour (Colours::black.withAlpha (0.5f));
        g.drawEllipse (Rectangle<float> (26.0f, 26.0f).withCentre (jack), 0.8f);
        auto plug = Rectangle<float> (14.0f, 30.0f).withCentre (jack.translated (0.0f, 8.0f));
        g.setGradientFill (ColourGradient (Colour (0xff3a3c41), plug.getX(), plug.getY(), Colour (0xff0b0b0d), plug.getRight(), plug.getY(), false));
        g.fillRoundedRectangle (plug, 4.0f);
        g.setColour (Colours::white.withAlpha (0.18f));
        g.drawRoundedRectangle (plug, 4.0f, 0.7f);
        g.setColour (ink.withAlpha (0.8f));
        g.setFont (spaced (9.0f, true, 0.4f));
        g.drawText ("INPUT", Rectangle<float> (60.0f, 12.0f).withCentre (jack.translated (0.0f, -26.0f)), Justification::centred);
    }

    // standby + power toggles and the jewel pilot lamp
    {
        const float sx0 = pn.getRight() - 280.0f, sy = pn.getCentreY() + 6.0f;
        for (int i = 0; i < 2; ++i)
        {
            const auto sw = Point<float> (sx0 + (float) i * 42.0f, sy);
            g.setColour (ink.withAlpha (0.8f));
            g.setFont (spaced (8.0f, true, 0.3f));
            g.drawText (i == 0 ? "ON" : "POWER", Rectangle<float> (50.0f, 10.0f).withCentre (sw.translated (0.0f, -26.0f)), Justification::centred);
            g.drawText (i == 0 ? "STANDBY" : "OFF", Rectangle<float> (50.0f, 10.0f).withCentre (sw.translated (0.0f, 26.0f)), Justification::centred);
            g.setGradientFill (ColourGradient (Colour (0xffeceef0), sw.x - 8.0f, sw.y - 8.0f, Colour (0xff5d6067), sw.x + 8.0f, sw.y + 8.0f, false));
            g.fillEllipse (Rectangle<float> (17.0f, 17.0f).withCentre (sw));
            g.setColour (Colours::black.withAlpha (0.5f));
            g.drawEllipse (Rectangle<float> (17.0f, 17.0f).withCentre (sw), 0.8f);
            Path bat;   // the bat lever, thrown up (on)
            bat.addRoundedRectangle (Rectangle<float> (6.0f, 18.0f).withCentre (sw.translated (0.0f, -8.0f)), 3.0f);
            g.setColour (Colours::black.withAlpha (0.35f));
            g.fillPath (bat, AffineTransform::translation (1.5f, 2.0f));
            g.setGradientFill (ColourGradient (Colour (0xfff7f8f9), sw.x - 3.0f, sw.y, Colour (0xff80848b), sw.x + 3.0f, sw.y, false));
            g.fillPath (bat);
        }
        const auto lamp = Point<float> (pn.getRight() - 172.0f, sy);
        if (shownActive)
        {
            g.setGradientFill (ColourGradient (accent.withAlpha (0.55f), lamp.x, lamp.y, accent.withAlpha (0.0f), lamp.x + 30.0f, lamp.y, true));
            g.fillEllipse (Rectangle<float> (60.0f, 60.0f).withCentre (lamp));
        }
        g.setGradientFill (ColourGradient (Colour (0xffeceef0), lamp.x - 14.0f, lamp.y - 14.0f, Colour (0xff4c4f55), lamp.x + 14.0f, lamp.y + 14.0f, false));
        g.fillEllipse (Rectangle<float> (30.0f, 30.0f).withCentre (lamp));
        ColourGradient jewel (shownActive ? accent.brighter (0.9f) : accent.darker (1.5f), lamp.x - 3.0f, lamp.y - 4.0f,
                              shownActive ? accent.darker (0.4f) : Colour (0xff101012), lamp.x + 10.0f, lamp.y + 10.0f, true);
        g.setGradientFill (jewel);
        g.fillEllipse (Rectangle<float> (21.0f, 21.0f).withCentre (lamp));
        g.setColour (Colours::white.withAlpha (shownActive ? 0.8f : 0.3f));
        g.fillEllipse (Rectangle<float> (5.0f, 4.0f).withCentre (lamp.translated (-3.5f, -4.0f)));
    }

    // the maker's mark, printed on the faceplate's right corner
    {
        const auto area = Rectangle<float> (pn.getRight() - 136.0f, pn.getY() + 12.0f, 112.0f, pn.getHeight() - 24.0f);
        auto lf = engraved (26.0f, 0.12f);
        g.setFont (lf);
        const auto wordArea = area.withHeight (34.0f).withCentre (area.getCentre().translated (0.0f, -8.0f));
        // stamped into the plate: a lit lower lip, then the dark cut
        g.setColour (Colours::white.withAlpha (light ? 0.7f : 0.18f));
        g.drawText ("EMBER", wordArea.translated (0.0f, 1.0f), Justification::centred);
        g.setColour (ink.withAlpha (0.9f));
        g.drawText ("EMBER", wordArea, Justification::centred);
        g.setColour (ink.withAlpha (0.65f));
        g.setFont (engraved (10.0f, 0.3f));
        g.drawText (EmberAmpProcessor::ampName (amp).toUpperCase(), area.withHeight (12.0f).withCentre (area.getCentre().translated (0.0f, 18.0f)), Justification::centred);
    }
}

void AmpPage::resized()
{
    cache = {};
    auto r = getLocalBounds();
    cabTop = r.removeFromBottom (110);
    r.removeFromBottom (18);                                   // space for the feet
    head = r.reduced (30, 6).withTrimmedTop (18);              // and the handle

    auto inner = head.reduced (30, 28);
    panel  = inner.removeFromBottom (juce::jmax (120, juce::roundToInt ((float) inner.getHeight() * 0.40f)));
    grille = inner.withTrimmedBottom (6);

    // knobs across the faceplate, between the input jack and the power switches
    auto kr = panel.withTrimmedLeft (100).withTrimmedRight (300).reduced (0, 6);
    const int kw = kr.getWidth() / knobs.size();
    for (auto* k : knobs)
        k->setBounds (kr.removeFromLeft (kw).reduced (2, 0));

    // cab strip: [CAB] cab · mic · position · distance [EDIT CAB] | IR name [LOAD IR] [CLEAR]
    auto strip = cabTop.withTrimmedTop (22).withTrimmedBottom (4).reduced (60, 0).withTrimmedLeft (60);   // clear of the cable
    auto centreRow = [] (juce::Rectangle<int> col, int h) { return col.withSizeKeepingCentre (col.getWidth(), h); };
    cabButton.setBounds (centreRow (strip.removeFromLeft (84), 34));
    strip.removeFromLeft (16);
    clearIRButton.setBounds (centreRow (strip.removeFromRight (80), 28));
    strip.removeFromRight (8);
    loadIRButton.setBounds (centreRow (strip.removeFromRight (96), 28));
    strip.removeFromRight (12);
    irLabel.setBounds (centreRow (strip.removeFromRight (180), 28));
    strip.removeFromRight (12);
    editCabButton.setBounds (centreRow (strip.removeFromRight (100), 28));
    strip.removeFromRight (12);
    cabSummary.setBounds (centreRow (strip, 28));
}

//==============================================================================
PedalUnit::PedalUnit (juce::AudioProcessorValueTreeState& state, const juce::String& n, juce::Colour b,
                      const juce::String& onParam, std::vector<std::pair<juce::String, juce::String>> ks)
    : name (n), body (b)
{
    for (auto& [id, title] : ks)
    {
        addAndMakeVisible (knobs.add (new Knob (state, id, title, body.brighter (0.6f).withSaturation (0.5f), "stomp", Palette::text, 10.0f)));
    }

    footswitch.setClickingTogglesState (true);
    footswitch.getProperties().set ("footswitch", true);
    footswitch.setTooltip ("On / off");
    footswitch.onStateChange = [this] { refresh(); };   // LED and lettering follow the click at once, not on the next timer tick
    addAndMakeVisible (footswitch);
    footAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (state, onParam, footswitch);
}

void PedalUnit::refresh()
{
    if (footswitch.getToggleState() != shownOn) { shownOn = footswitch.getToggleState(); repaint(); }
}

void PedalUnit::paint (juce::Graphics& g)
{
    if (cacheOn != footswitch.getToggleState()) { cacheOn = footswitch.getToggleState(); cache = {}; }
    paintCached (*this, g, cache, [this] (juce::Graphics& cg) { drawPedal (cg); });
}

void PedalUnit::drawPedal (juce::Graphics& g)
{
    using namespace juce;
    const bool on = footswitch.getToggleState();
    auto r = getLocalBounds().toFloat().reduced (9.0f, 4.0f);   // room for the side jacks and the top jack
    r.removeFromTop (6.0f);
    const float corner = jmin (14.0f, r.getWidth() * 0.09f);
    // a deep, dark version of the pedal's colour: real paint, not a flat swatch
    const auto paint = body.withSaturation (jmin (0.55f, body.getSaturation())).withBrightness (0.24f);
    const auto line  = body.withSaturation (jmin (0.5f, body.getSaturation())).withBrightness (0.78f);

    // side jacks (in / out) and the 9V jack on top, behind the enclosure
    for (float sx : { r.getX() - 6.0f, r.getRight() - 4.0f })
    {
        const auto nut = Rectangle<float> (10.0f, 24.0f).withCentre ({ sx + 5.0f, r.getY() + r.getHeight() * 0.52f });
        g.setGradientFill (ColourGradient (Colour (0xffd9dce0), nut.getX(), nut.getY(), Colour (0xff55595f), nut.getX(), nut.getBottom(), false));
        g.fillRoundedRectangle (nut, 2.0f);
        g.setColour (Colours::black.withAlpha (0.4f));
        for (float y = nut.getY() + 5.0f; y < nut.getBottom() - 3.0f; y += 4.0f)
            g.drawHorizontalLine ((int) y, nut.getX(), nut.getRight());
    }
    {
        const auto dc = Rectangle<float> (22.0f, 9.0f).withCentre ({ r.getCentreX(), r.getY() - 2.0f });
        g.setGradientFill (ColourGradient (Colour (0xff3a3c41), dc.getX(), dc.getY(), Colour (0xff0b0b0d), dc.getX(), dc.getBottom(), false));
        g.fillRoundedRectangle (dc, 2.0f);
    }

    // cast shadow on the board, then the die-cast enclosure with a bevelled edge
    Path shell; shell.addRoundedRectangle (r, corner);
    DropShadow (Colours::black.withAlpha (0.8f), 18, { 0, 9 }).drawForPath (g, shell);
    g.setGradientFill (ColourGradient (paint.brighter (0.9f), r.getX(), r.getY(), paint.darker (0.7f), r.getRight(), r.getBottom(), false));
    g.fillPath (shell);
    const auto f = r.reduced (2.5f);
    Path face; face.addRoundedRectangle (f, corner - 2.0f);
    ColourGradient metal (paint.brighter (0.3f), f.getX(), f.getY(), paint.darker (0.3f), f.getX(), f.getBottom(), false);
    metal.addColour (0.25, paint.brighter (0.38f));
    g.setGradientFill (metal);
    g.fillPath (face);
    fillTextured (g, face, tolexTexture(), 0.3f);   // fine powder-coat grain
    g.setColour (Colours::black.withAlpha (0.6f));
    g.strokePath (shell, PathStrokeType (1.0f));

    // a fine printed border in the pedal's colour
    Path inset; inset.addRoundedRectangle (f.reduced (7.0f), jmax (2.0f, corner - 7.0f));
    g.setColour (line.withAlpha (on ? 0.75f : 0.4f));
    g.strokePath (inset, PathStrokeType (1.0f));

    // name, engraved caps
    g.setFont (engraved (jmin (15.0f, r.getWidth() * 0.105f), 0.12f));
    g.setColour (Colours::black.withAlpha (0.5f));
    g.drawFittedText (name.toUpperCase(), nameArea.translated (0.0f, 1.0f).toNearestInt(), Justification::centred, 1, 0.6f);
    g.setColour (Colour (0xfff1eee8).withAlpha (on ? 0.95f : 0.6f));
    g.drawFittedText (name.toUpperCase(), nameArea.toNearestInt(), Justification::centred, 1, 0.6f);

    // status LED in a chrome bezel, above the footswitch
    const auto led = Rectangle<float> (7.0f, 7.0f).withCentre ({ r.getCentreX(), (float) footswitch.getY() - 11.0f });
    if (on)
    {
        g.setGradientFill (ColourGradient (Colour (0xffff3b30).withAlpha (0.7f), led.getCentreX(), led.getCentreY(), Colour (0x00ff3b30), led.getCentreX() + 12.0f, led.getCentreY(), true));
        g.fillEllipse (led.expanded (10.0f));
    }
    g.setGradientFill (ColourGradient (Colour (0xffe6e8eb), led.getX() - 2.0f, led.getY() - 2.0f, Colour (0xff53575d), led.getRight() + 2.0f, led.getBottom() + 2.0f, false));
    g.fillEllipse (led.expanded (2.5f));
    g.setGradientFill (ColourGradient (on ? Colour (0xffffb0a8) : Colour (0xff4a1c19), led.getCentreX() - 1.0f, led.getCentreY() - 1.5f,
                                       on ? Colour (0xffe0281e) : Colour (0xff1e0b0a), led.getRight(), led.getBottom(), true));
    g.fillEllipse (led);
}

void PedalUnit::resized()
{
    cache = {};
    auto r = getLocalBounds().reduced (12, 0);
    r.removeFromTop (22);                                    // top jack + edge
    const int fs = juce::jmin (50, r.getWidth() / 2);
    footswitch.setBounds (r.removeFromBottom (fs + 12).withSizeKeepingCentre (fs, fs));
    r.removeFromBottom (18);                                 // LED
    nameArea = r.removeFromBottom (24).toFloat();
    r.removeFromBottom (2);
    // knobs in one row, every one the same big size: each takes a third of the width
    const int n = knobs.size();
    const int cellW = r.getWidth() / 3, cellH = juce::jmin (r.getHeight(), 100);
    auto row = r.withSizeKeepingCentre (cellW * n, cellH);
    for (auto* k : knobs)
        k->setBounds (row.removeFromLeft (cellW));
}

//==============================================================================
PedalsPage::PedalsPage (EmberAmpProcessor& p)
    : gatePedal   (p.apvts, "Gate",       juce::Colour (0xff7a8794), "gateOn",   { { "gate", "Threshold" } }),
      compPedal   (p.apvts, "Compressor", juce::Colour (0xff3d8f74), "compOn",   { { "sustain", "Sustain" } }),
      odPedal     (p.apvts, "Overdrive",  juce::Colour (0xff5d9b3a), "odOn",     { { "boost", "Drive" } }),
      dsPedal     (p.apvts, "Distortion", juce::Colour (0xffd9822b), "dsOn",     { { "dsDist", "Dist" }, { "dsTone", "Tone" }, { "dsLevel", "Level" } }),
      pitchPedal  (p.apvts, "Pitch",      juce::Colour (0xff7d5fc4), "pitchOn",  { { "pitch", "Shift" }, { "pitchMix", "Mix" } }),
      chorusPedal (p.apvts, "Chorus",     juce::Colour (0xff3f9fb0), "chorusOn", { { "chorusRate", "Rate" }, { "chorusDepth", "Depth" }, { "chorusMix", "Mix" } }),
      delayPedal  (p.apvts, "Delay",      juce::Colour (0xff3a74b4), "delayOn",  { { "delayTime", "Time" }, { "delayFeedback", "Repeats" }, { "delayMix", "Mix" } }),
      reverbPedal (p.apvts, "Reverb",     juce::Colour (0xff8a7c6c), "reverbOn", { { "reverbSize", "Size" }, { "reverbMix", "Mix" } })
{
    for (auto* u : { &gatePedal, &compPedal, &odPedal, &dsPedal, &pitchPedal, &chorusPedal, &delayPedal, &reverbPedal })
        addAndMakeVisible (u);
}

void PedalsPage::refresh()
{
    for (auto* u : { &gatePedal, &compPedal, &odPedal, &dsPedal, &pitchPedal, &chorusPedal, &delayPedal, &reverbPedal })
        u->refresh();
}

void PedalsPage::paint (juce::Graphics& g)
{
    paintCached (*this, g, cache, [this] (juce::Graphics& cg) { drawBoard (cg); });
}

void PedalsPage::drawBoard (juce::Graphics& g)
{
    using namespace juce;
    // two pedalboards: dark aluminium frames with slatted rails, pedals patched together with short cables
    for (auto [row, label] : { std::pair<Rectangle<int>, const char*> { row1, "BEFORE THE AMP" }, { row2, "AFTER THE AMP" } })
    {
        const auto rr = row.toFloat();
        g.setColour (Palette::muted);
        g.setFont (engraved (11.0f, 0.3f));
        g.drawText (label, Rectangle<float> (rr.getX() + 6.0f, rr.getY() - 20.0f, 300.0f, 18.0f), Justification::centredLeft);

        const auto board = rr.withTrimmedTop (rr.getHeight() * 0.18f).withTrimmedBottom (-10.0f);
        Path b; b.addRoundedRectangle (board, 6.0f);
        DropShadow (Colours::black.withAlpha (0.7f), 24, { 0, 10 }).drawForPath (g, b);
        // one smooth slab: soft top light, fine grain, a thin brushed lip along the front edge
        g.setGradientFill (ColourGradient (Colour (0xff1d1e22), board.getX(), board.getY(), Colour (0xff09090b), board.getX(), board.getBottom(), false));
        g.fillPath (b);
        fillTextured (g, b, tolexTexture(), 0.25f);
        fillBrushed (g, board.withTop (board.getBottom() - 6.0f).reduced (6.0f, 0.0f), Colour (0xff4a4d53), Colour (0xff1c1d21), 0.03f);
        g.setColour (Colours::white.withAlpha (0.08f));
        g.drawRoundedRectangle (board.reduced (0.5f), 6.0f, 1.0f);
    }

    // patch cables: out of each pedal's right jack, into the next one's left jack
    auto jackY = [] (Rectangle<int> b) { return (float) b.getY() + 10.0f + ((float) b.getHeight() - 14.0f) * 0.52f; };
    auto cable = [&g] (Point<float> from, Point<float> to)
    {
        Path c;
        c.startNewSubPath (from);
        const float sag = 3.0f + std::abs (to.x - from.x) * 0.04f;   // short flat patch cable, barely sagging
        c.quadraticTo ({ (from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f + sag }, to);
        g.setColour (Colours::black.withAlpha (0.45f));
        g.strokePath (c, PathStrokeType (7.0f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (2.0f, 4.0f));
        g.setColour (Colour (0xff111214));
        g.strokePath (c, PathStrokeType (6.0f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour (Colours::white.withAlpha (0.16f));
        g.strokePath (c, PathStrokeType (1.4f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (0.0f, -1.6f));
        for (auto [p, dir] : { std::pair<Point<float>, float> { from, 1.0f }, { to, -1.0f } })
        {
            const auto plug = Rectangle<float> (12.0f, 9.0f).withCentre (p.translated (dir * 4.0f, 0.0f));
            g.setGradientFill (ColourGradient (Colour (0xffe3e5e8), plug.getX(), plug.getY(), Colour (0xff5a5e64), plug.getX(), plug.getBottom(), false));
            g.fillRoundedRectangle (plug, 2.0f);
        }
    };
    auto chain = [&] (std::initializer_list<Rectangle<int>> boxes)
    {
        const Rectangle<int>* prev = nullptr;
        for (auto& bx : boxes)
        {
            if (prev != nullptr)
                cable ({ (float) prev->getRight() + 2.0f, jackY (*prev) }, { (float) bx.getX() - 2.0f, jackY (bx) });
            prev = &bx;
        }
    };
    chain ({ pitchPedal.getBounds(), gatePedal.getBounds(), compPedal.getBounds(), odPedal.getBounds(), dsPedal.getBounds() });
    chain ({ chorusPedal.getBounds(), delayPedal.getBounds(), reverbPedal.getBounds() });
}

void PedalsPage::resized()
{
    cache = {};
    // two rows: 5 pedals before the amp, 3 after it.
    auto r = getLocalBounds().reduced (24, 4);
    const int rowGap = 26;
    const int rowH = (r.getHeight() - rowGap - 20) / 2;
    r.removeFromTop (20);
    row1 = r.removeFromTop (rowH);
    r.removeFromTop (rowGap);
    row2 = r.removeFromTop (rowH);

    const int pedalH = rowH - 6;
    const int pedalW = juce::jmin (200, (row1.getWidth() - 4 * 26) / 5);   // wide enough for three full-size knobs in a row
    const int gap = 26;
    auto place = [&] (juce::Rectangle<int> row, std::initializer_list<juce::Component*> items, int extraLeft)
    {
        const int n = (int) items.size();
        const int total = n * pedalW + (n - 1) * gap + extraLeft;
        auto x = row.getCentreX() - total / 2 + extraLeft;
        for (auto* c : items)
        {
            c->setBounds (x, row.getY(), pedalW, pedalH);
            x += pedalW + gap;
        }
        return row.getCentreX() - total / 2;
    };
    place (row1, { &pitchPedal, &gatePedal, &compPedal, &odPedal, &dsPedal }, 0);   // signal order
    place (row2, { &chorusPedal, &delayPedal, &reverbPedal }, 0);
}


//==============================================================================
CabPage::CabPage (EmberAmpEditor& e, EmberAmpProcessor& p) : ed (e), proc (p)
{
    title.setFont (spaced (13.0f, true, 0.3f));
    addAndMakeVisible (title);
    for (auto* l : { &cabTitle, &micTitle, &irTitle })
    {
        l->setFont (engraved (11.0f, 0.3f));
        l->setColour (juce::Label::textColourId, Palette::text.withAlpha (0.8f));
        l->setJustificationType (juce::Justification::centred);
        addAndMakeVisible (l);
    }
    cabTitle.setText ("CABINET", juce::dontSendNotification);
    micTitle.setText ("MIC 1", juce::dontSendNotification);
    irTitle.setText ("IMPULSE RESPONSE", juce::dontSendNotification);
    hint.setFont (juce::FontOptions (12.0f));
    hint.setColour (juce::Label::textColourId, Palette::muted);
    hint.setJustificationType (juce::Justification::centred);
    hint.setText ("Grab a mic and drag it across the cone  -  click another speaker to move it there  -  scroll up / down for closer or further", juce::dontSendNotification);
    hint.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (hint);

    // a picker per setting, with arrows to step through: the same as the preset bar
    auto setupPicker = [this] (juce::ComboBox& box, juce::TextButton& prev, juce::TextButton& next, const juce::StringArray& names, const char* id)
    {
        box.addItemList (names, 1);
        box.setJustificationType (juce::Justification::centred);
        box.onChange = [this, &box, id] { if (box.getSelectedItemIndex() >= 0) setParam (id, (float) box.getSelectedItemIndex()); };
        prev.getProperties().set ("iconOnly", "left");
        next.getProperties().set ("iconOnly", "right");
        auto step = [this, &box, id] (int dir)
        {
            const int n = box.getNumItems();
            setParam (id, (float) ((juce::roundToInt (value (id)) + dir + n) % n));
        };
        prev.onClick = [step] { step (-1); };
        next.onClick = [step] { step (1); };
        for (auto* c : { (juce::Component*) &box, (juce::Component*) &prev, (juce::Component*) &next })
            addAndMakeVisible (c);
    };
    setupPicker (micBox, micPrev, micNext, EmberAmpProcessor::micNames(), "mic");
    setupPicker (cabBox, cabPrev, cabNext, EmberAmpProcessor::cabNames(), "cabModel");
    setupPicker (mic2Box, mic2Prev, mic2Next, EmberAmpProcessor::micNames(), "mic2");
    mic2OnButton.setTooltip ("A second mic on another speaker of the 4x12, blended with mic 1");
    phase2Button.setTooltip ("Flip mic 2's polarity: changes how the two mics combine");
    for (auto* b : { &mic2OnButton, &phase2Button }) addAndMakeVisible (b);
    mic2Note.setText ("4x12 cabs only", juce::dontSendNotification);
    mic2Note.setFont (juce::FontOptions (12.0f));
    mic2Note.setColour (juce::Label::textColourId, Palette::muted);
    mic2Note.setJustificationType (juce::Justification::centred);
    addAndMakeVisible (mic2Note);

    irLabel.setFont (spaced (12.0f, false, 0.05f));
    irLabel.setJustificationType (juce::Justification::centred);
    irLabel.setMinimumHorizontalScale (0.7f);
    addAndMakeVisible (irLabel);
    addAndMakeVisible (cabOn);
    for (auto* b : { &loadIRButton, &clearIRButton }) addAndMakeVisible (b);
    loadIRButton.onClick  = [this] { if (amp >= 0) ed.ampPages[amp]->chooseIR(); };
    clearIRButton.onClick = [this] { if (amp >= 0) { proc.clearIR (amp); ed.ampPages[amp]->refresh(); refresh(); } };

    bindToAmp (proc.getSelectedAmp());
    startTimerHz (60);
}

void CabPage::timerCallback()
{
    if (! isShowing() || amp < 0) return;
    // follow the parameters every frame (not just on the slower page refresh), then ease toward them
    refresh();
    bool moved = false;
    auto ease = [&moved] (float tPos, float tDist, juce::Point<float> tCentre, float& aPos, float& aDist, juce::Point<float>& aCentre, bool grabbed)
    {
        if (aPos < 0.0f || grabbed) { aPos = tPos; }
        if (aDist < 0.0f) { aDist = tDist; aCentre = tCentre; }
        const float k = 0.28f;   // ease: a fraction of the way there each frame (about 90 ms to settle)
        const float dp = tPos - aPos, dd = tDist - aDist;
        const auto dc = tCentre - aCentre;
        if (std::abs (dp) < 0.0005f && std::abs (dd) < 0.0005f && dc.getDistanceFromOrigin() < 0.2f)
        {
            if (aPos != tPos || aDist != tDist || aCentre != tCentre) { aPos = tPos; aDist = tDist; aCentre = tCentre; moved = true; }
            return;
        }
        aPos += dp * k; aDist += dd * k; aCentre += dc * k;
        moved = true;
    };
    ease (juce::jlimit (0.0f, 1.0f, value ("micPos")), juce::jlimit (0.0f, 1.0f, value ("micDist")), speakerCentreAt (mikedSpeakerOf (0)),
          animPos, animDist, animCentre, dragging && activeMic == 0);
    if (mic2Shown())
        ease (juce::jlimit (0.0f, 1.0f, value ("mic2Pos")), juce::jlimit (0.0f, 1.0f, value ("mic2Dist")), speakerCentreAt (mikedSpeakerOf (1)),
              anim2Pos, anim2Dist, anim2Centre, dragging && activeMic == 1);
    if (moved) repaint (cabView.expanded (30));
}

juce::RangedAudioParameter* CabPage::param (const char* id) const
{
    return proc.apvts.getParameter (EmberAmpProcessor::ampParamID (amp, id));
}

float CabPage::value (const char* id) const
{
    return proc.apvts.getRawParameterValue (EmberAmpProcessor::ampParamID (amp, id))->load();
}

void CabPage::setParam (const char* id, float v)
{
    if (auto* prm = param (id))
    {
        prm->beginChangeGesture();
        prm->setValueNotifyingHost (prm->convertTo0to1 (v));
        prm->endChangeGesture();
    }
    refresh();
}

// the page always edits the amp you hear
void CabPage::bindToAmp (int a)
{
    amp = juce::jlimit (0, (int) EmberAmpProcessor::numAmps - 1, a);
    const auto accent = EmberAmpEditor::ampAccent (amp);
    posKnob  = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "micPos"),  "Position", accent, "ring", Palette::text, 12.0f);
    distKnob = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "micDist"), "Distance", accent, "ring", Palette::text, 12.0f);
    addAndMakeVisible (*posKnob);
    addAndMakeVisible (*distKnob);
    pos2Knob   = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "mic2Pos"),   "Position", accent, "ring", Palette::text, 12.0f);
    dist2Knob  = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "mic2Dist"),  "Distance", accent, "ring", Palette::text, 12.0f);
    level2Knob = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "mic2Level"), "Level",    accent, "ring", Palette::text, 12.0f);
    roomKnob   = std::make_unique<Knob> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "roomLevel"), "Room",     accent, "ring", Palette::text, 11.0f);
    for (auto* k : { pos2Knob.get(), dist2Knob.get(), level2Knob.get(), roomKnob.get() }) addAndMakeVisible (k);
    mic2OnAtt.reset();
    phase2Att.reset();
    mic2OnAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "mic2On"), mic2OnButton);
    phase2Att = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "mic2Phase"), phase2Button);
    setAccent (mic2OnButton, accent);
    setAccent (phase2Button, accent);
    activeMic = 0;
    anim2Pos = anim2Dist = -1.0f;
    shownSpk2 = shownMic2 = shownPos2 = shownDist2 = -1.0f;
    cabOnAtt.reset();
    cabOnAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, EmberAmpProcessor::ampParamID (amp, "cab"), cabOn);
    setAccent (cabOn, accent);
    title.setText ("CAB  -  " + EmberAmpProcessor::ampName (amp).toUpperCase() + " AMP", juce::dontSendNotification);
    shownCab = shownMic = shownPos = shownDist = shownSpk = -1.0f;
    animPos = animDist = -1.0f;
    resized();
    refresh();
}

void CabPage::refresh()
{
    if (proc.getSelectedAmp() != amp)
        bindToAmp (proc.getSelectedAmp());

    const bool ir = proc.hasIR (amp);
    irLabel.setText (ir ? proc.getIRFile (amp).getFileNameWithoutExtension() : juce::String ("None - using the cabinet and mic below"),
                     juce::dontSendNotification);
    irLabel.setColour (juce::Label::textColourId, ir ? EmberAmpEditor::ampAccent (amp) : Palette::muted);
    clearIRButton.setEnabled (ir);
    for (auto* c : { (juce::Component*) &cabBox, (juce::Component*) &micBox, (juce::Component*) &cabPrev,
                     (juce::Component*) &cabNext, (juce::Component*) &micPrev, (juce::Component*) &micNext })
        c->setEnabled (! ir);
    posKnob->setEnabled (! ir);
    distKnob->setEnabled (! ir);
    roomKnob->setEnabled (! ir);
    // mic 2 lives on 4x12 cabs only: elsewhere its column greys out
    const bool four = EmberAmpProcessor::speakersInCab (juce::roundToInt (value ("cabModel"))) == 4;
    for (auto* c : { (juce::Component*) &mic2OnButton, (juce::Component*) &mic2Box, (juce::Component*) &mic2Prev, (juce::Component*) &mic2Next,
                     (juce::Component*) pos2Knob.get(), (juce::Component*) dist2Knob.get(), (juce::Component*) level2Knob.get(), (juce::Component*) &phase2Button })
    {
        c->setEnabled (! ir && four);
        c->setAlpha (four ? 1.0f : 0.35f);   // greyed out, so it reads as not available on this cab
    }
    mic2Note.setVisible (! four);
    if (mic2Box.getSelectedItemIndex() != juce::roundToInt (value ("mic2"))) mic2Box.setSelectedItemIndex (juce::roundToInt (value ("mic2")), juce::dontSendNotification);

    const float cab = value ("cabModel"), mic = value ("mic"), pos = value ("micPos"), dist = value ("micDist"), spk = value ("micSpeaker");
    const bool on = cabOn.getToggleState();
    if (cabBox.getSelectedItemIndex() != juce::roundToInt (cab)) cabBox.setSelectedItemIndex (juce::roundToInt (cab), juce::dontSendNotification);
    if (micBox.getSelectedItemIndex() != juce::roundToInt (mic)) micBox.setSelectedItemIndex (juce::roundToInt (mic), juce::dontSendNotification);
    const float mic2 = value ("mic2"), pos2 = value ("mic2Pos"), dist2 = value ("mic2Dist"), spk2 = value ("mic2Speaker");
    const bool mic2On = value ("mic2On") > 0.5f;
    if (cab != shownCab || mic != shownMic || pos != shownPos || dist != shownDist || ir != shownIR || on != shownOn || spk != shownSpk
         || mic2 != shownMic2 || pos2 != shownPos2 || dist2 != shownDist2 || spk2 != shownSpk2 || mic2On != shownMic2On)
    {
        shownCab = cab; shownMic = mic; shownPos = pos; shownDist = dist; shownIR = ir; shownOn = on; shownSpk = spk;
        shownMic2 = mic2; shownPos2 = pos2; shownDist2 = dist2; shownSpk2 = spk2; shownMic2On = mic2On;
        repaint (cabView.expanded (30));
    }
    if (! mic2Shown()) activeMic = 0;
}

int CabPage::speakerCount() const
{
    return EmberAmpProcessor::speakersInCab (juce::roundToInt (shownCab));
}

int CabPage::mikedSpeakerOf (int mic) const
{
    return juce::jlimit (0, speakerCount() - 1, juce::roundToInt (mic == 1 ? shownSpk2 : shownSpk) - 1);
}

int CabPage::mikedSpeaker() const
{
    return mikedSpeakerOf (activeMic);
}

bool CabPage::mic2Shown() const
{
    return speakerCount() == 4 && shownMic2On;
}

juce::String CabPage::idFor (const char* base) const
{
    const juce::String b (base);
    return activeMic == 1 ? "mic2" + b.substring (3) : b;
}

// speakers: 1x12 = one in the middle; 2x12 = left, right; 4x12 = top-left, top-right, bottom-left, bottom-right
juce::Point<float> CabPage::speakerCentreAt (int i) const
{
    const auto v = cabView.toFloat().reduced (40.0f, 36.0f);
    const int n = speakerCount();
    if (n == 1) return v.getCentre();
    if (n == 2) return { v.getX() + v.getWidth() * (i == 0 ? 0.27f : 0.73f), v.getCentreY() };
    return { v.getX() + v.getWidth() * (i % 2 == 0 ? 0.27f : 0.73f), v.getY() + v.getHeight() * (i < 2 ? 0.27f : 0.73f) };
}

juce::Point<float> CabPage::speakerCentre() const
{
    return speakerCentreAt (mikedSpeaker());
}

float CabPage::speakerRadius() const
{
    const auto v = cabView.toFloat().reduced (40.0f, 36.0f);
    const int n = speakerCount();
    if (n == 1) return juce::jmin (v.getWidth(), v.getHeight()) * 0.40f;
    if (n == 2) return juce::jmin (v.getWidth() * 0.22f, v.getHeight() * 0.40f);
    return juce::jmin (v.getWidth() * 0.21f, v.getHeight() * 0.22f);
}

void CabPage::drawCab (juce::Graphics& g, float alpha, juce::Colour accent)
{
    using namespace juce;
    const auto theme = AmpPage::themeFor (amp);

    // ---- the control columns: thin rules between the groups, nothing else
    for (auto col : { leftCol, rightCol })
    {
        const auto c = col.toFloat().reduced (24.0f, 0.0f);
        g.setColour (Colours::white.withAlpha (0.14f));
        for (float y : { c.getY() + 58.0f, c.getY() + 192.0f })
            g.drawHorizontalLine ((int) y, c.getX(), c.getRight());
    }

    // ---- the cabinet, front on: the same tolex, piping and corner caps as the amp heads
    const auto v = cabView.toFloat();
    const float R = 14.0f;
    Path box; box.addRoundedRectangle (v, R);
    DropShadow (Colours::black.withAlpha (0.75f), 34, { 0, 16 }).drawForPath (g, box);
    g.setGradientFill (ColourGradient (theme.chassisTop, v.getX(), v.getY(), theme.chassisBottom, v.getX(), v.getBottom(), false));
    g.fillPath (box);
    fillTextured (g, box, leatherTexture());
    {
        g.saveState();
        g.reduceClipRegion (box);
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.07f), v.getCentreX(), v.getY(), Colours::black.withAlpha (0.35f), v.getCentreX(), v.getBottom(), false));
        g.fillRect (v);
        ColourGradient ends (Colours::black.withAlpha (0.35f), v.getX(), v.getCentreY(), Colours::black.withAlpha (0.35f), v.getRight(), v.getCentreY(), false);
        ends.addColour (0.12, Colours::transparentBlack);
        ends.addColour (0.88, Colours::transparentBlack);
        g.setGradientFill (ends);
        g.fillRect (v);
        g.restoreState();
    }
    g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.22f), v.getCentreX(), v.getY(), Colours::transparentWhite, v.getCentreX(), v.getY() + 6.0f, false));
    g.strokePath (box, PathStrokeType (1.6f));
    {
        Path pipe; pipe.addRoundedRectangle (v.reduced (10.0f), R - 5.0f);
        g.setColour (Colours::black.withAlpha (0.6f));
        g.strokePath (pipe, PathStrokeType (1.6f), AffineTransform::translation (0.0f, 1.2f));
        g.setColour (theme.grilleLine.withAlpha (0.55f));
        g.strokePath (pipe, PathStrokeType (1.2f));
    }
    for (auto [cx, cy, dx, dy] : { std::tuple<float, float, float, float> { v.getX(), v.getY(), 1.0f, 1.0f }, { v.getRight(), v.getY(), -1.0f, 1.0f },
                                   { v.getX(), v.getBottom(), 1.0f, -1.0f }, { v.getRight(), v.getBottom(), -1.0f, -1.0f } })
    {
        const auto cr = Rectangle<float> (cx - (dx < 0 ? 30.0f : 3.0f), cy - (dy < 0 ? 30.0f : 3.0f), 33.0f, 33.0f);
        g.setColour (Colours::black.withAlpha (0.5f));
        g.fillRoundedRectangle (cr.translated (0.0f, 2.0f), 9.0f);
        g.setGradientFill (ColourGradient (Colour (0xff5a5d64), cr.getX(), cr.getY(), Colour (0xff151619), cr.getRight(), cr.getBottom(), false));
        g.fillRoundedRectangle (cr, 9.0f);
        g.setColour (Colours::white.withAlpha (0.22f));
        g.drawRoundedRectangle (cr.reduced (0.6f), 9.0f, 0.8f);
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.45f), cr.getX() + 8.0f, cr.getY() + 6.0f,
                                           Colours::transparentWhite, cr.getX() + 18.0f, cr.getY() + 14.0f, true));
        g.fillRoundedRectangle (cr.reduced (2.0f), 7.0f);
        const auto rv = cr.getCentre().translated (dx * 5.0f, dy * 5.0f);
        g.setGradientFill (ColourGradient (Colour (0xffc9ccd1), rv.x - 2.0f, rv.y - 2.0f, Colour (0xff4a4d53), rv.x + 2.0f, rv.y + 2.0f, false));
        g.fillEllipse (Rectangle<float> (5.0f, 5.0f).withCentre (rv));
    }

    // ---- open baffle: a dark board recessed into the box
    const auto baffle = v.reduced (30.0f, 28.0f);
    g.setColour (Colours::black.withAlpha (0.85f));
    g.fillRoundedRectangle (baffle.expanded (3.0f), 4.0f);
    {
        Path b; b.addRoundedRectangle (baffle, 3.0f);
        g.setGradientFill (ColourGradient (Colour (0xff1a1b1f), baffle.getX(), baffle.getY(), Colour (0xff09090b), baffle.getX(), baffle.getBottom(), false));
        g.fillPath (b);
        fillTextured (g, b, tolexTexture(), 0.6f);
        g.saveState();
        g.reduceClipRegion (b);
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.7f), 0.0f, baffle.getY(), Colours::transparentBlack, 0.0f, baffle.getY() + 22.0f, false));
        g.fillRect (baffle);
        g.restoreState();
    }

    // ---- speakers: stamped steel frame, surround roll, paper cone with ribs and fibres, glossy dust cap
    const int n = speakerCount();
    const float r = speakerRadius();
    for (int i = 0; i < n; ++i)
    {
        const auto c = speakerCentreAt (i);
        const bool miked = i == mikedSpeakerOf (0) || (mic2Shown() && i == mikedSpeakerOf (1));

        g.setColour (Colours::black.withAlpha (0.65f));
        g.fillEllipse (Rectangle<float> (r * 2.2f, r * 2.2f).withCentre (c.translated (0.0f, 4.0f)));
        // steel frame with mounting bolts
        g.setGradientFill (ColourGradient (Colour (0xff6a6d74).withMultipliedAlpha (alpha), c.x - r * 0.5f, c.y - r, Colour (0xff1a1b1e).withMultipliedAlpha (alpha), c.x + r * 0.5f, c.y + r, false));
        g.fillEllipse (Rectangle<float> (r * 2.12f, r * 2.12f).withCentre (c));
        for (int k = 0; k < 8; ++k)
        {
            const float a = MathConstants<float>::twoPi * (float) k / 8.0f + 0.39f;
            const auto bp = c + Point<float> (std::sin (a), -std::cos (a)) * (r * 1.0f);
            g.setColour (Colours::black.withAlpha (0.6f));
            g.fillEllipse (Rectangle<float> (6.0f, 6.0f).withCentre (bp.translated (0.4f, 0.8f)));
            g.setGradientFill (ColourGradient (Colour (0xffd5d8dc).withMultipliedAlpha (alpha), bp.x - 2.0f, bp.y - 2.0f, Colour (0xff55595f).withMultipliedAlpha (alpha), bp.x + 2.0f, bp.y + 2.0f, false));
            g.fillEllipse (Rectangle<float> (5.0f, 5.0f).withCentre (bp));
        }
        // surround roll: lit on the top-left, shadowed bottom-right
        g.setGradientFill (ColourGradient (Colour (0xff3a3b40), c.x - r * 0.6f, c.y - r * 0.8f, Colour (0xff060607), c.x + r * 0.6f, c.y + r * 0.8f, false));
        g.fillEllipse (Rectangle<float> (r * 1.94f, r * 1.94f).withCentre (c));
        // paper cone
        ColourGradient cone (Colour (0xff2b2b2e).withMultipliedAlpha (alpha), c.x - r * 0.25f, c.y - r * 0.3f, Colour (0xff0d0d0f), c.x + r * 0.9f, c.y + r * 0.9f, true);
        g.setGradientFill (cone);
        g.fillEllipse (Rectangle<float> (r * 1.76f, r * 1.76f).withCentre (c));
        g.setColour (Colours::white.withAlpha (0.025f));
        for (int k = 0; k < 72; ++k)   // paper fibres
        {
            const float a = MathConstants<float>::twoPi * (float) k / 72.0f;
            g.drawLine (c.x + r * 0.36f * std::sin (a), c.y - r * 0.36f * std::cos (a), c.x + r * 0.86f * std::sin (a), c.y - r * 0.86f * std::cos (a), 0.8f);
        }
        for (int k = 0; k < 7; ++k)    // pressed ribs
        {
            const float f = 0.42f + 0.065f * (float) k;
            g.setColour (Colours::white.withAlpha (0.05f));
            g.drawEllipse (Rectangle<float> (r * 2.0f * f, r * 2.0f * f).withCentre (c.translated (-0.5f, -0.8f)), 1.0f);
            g.setColour (Colours::black.withAlpha (0.4f));
            g.drawEllipse (Rectangle<float> (r * 2.0f * f, r * 2.0f * f).withCentre (c.translated (0.5f, 0.8f)), 1.0f);
        }
        // dust cap: a glossy dome
        const float dr = r * 0.32f;
        g.setColour (Colours::black.withAlpha (0.55f));
        g.fillEllipse (Rectangle<float> (dr * 2.15f, dr * 2.15f).withCentre (c.translated (0.0f, 1.5f)));
        g.setGradientFill (ColourGradient (Colour (0xff5d6067), c.x - dr * 0.4f, c.y - dr * 0.6f, Colour (0xff0e0f11), c.x + dr * 0.6f, c.y + dr, true));
        g.fillEllipse (Rectangle<float> (dr * 2.0f, dr * 2.0f).withCentre (c));
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.35f), c.x - dr * 0.3f, c.y - dr * 0.8f, Colours::transparentWhite, c.x - dr * 0.3f, c.y - dr * 0.1f, false));
        g.fillEllipse (Rectangle<float> (dr * 1.1f, dr * 0.7f).withCentre (c.translated (-dr * 0.2f, -dr * 0.45f)));
        // a soft key light across the whole driver
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.06f), c.x - r, c.y - r, Colours::transparentWhite, c.x, c.y, false));
        g.fillEllipse (Rectangle<float> (r * 2.0f, r * 2.0f).withCentre (c));

        if (miked)
        {
            g.setColour (accent.withAlpha (0.6f * alpha));
            g.drawEllipse (Rectangle<float> (r * 2.28f, r * 2.28f).withCentre (c), 1.6f);
        }
        // speaker number (click a speaker to mic it)
        g.setColour (Colours::white.withAlpha (miked ? 0.8f : 0.35f));
        g.setFont (engraved (11.0f, 0.2f));
        g.drawText (String (i + 1), Rectangle<float> (24.0f, 14.0f).withCentre (c.translated (-r * 0.8f, -r * 0.84f)), Justification::centred);
    }

    // ---- grille cloth stretched over the baffle: the speakers show through faintly
    {
        Path cloth; cloth.addRoundedRectangle (baffle, 3.0f);
        g.setColour (Colour (0xff111113).withAlpha (0.78f));
        g.fillPath (cloth);
        fillTextured (g, cloth, clothTexture(), 0.9f);
        g.saveState();
        g.reduceClipRegion (cloth);
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.05f), baffle.getCentreX(), baffle.getY(), Colours::black.withAlpha (0.35f), baffle.getCentreX(), baffle.getBottom(), false));
        g.fillRect (baffle);
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.6f), 0.0f, baffle.getY(), Colours::transparentBlack, 0.0f, baffle.getY() + 18.0f, false));
        g.fillRect (baffle);
        g.restoreState();
        // the miked speaker's outline and the speaker numbers stay readable on the cloth
        for (int i = 0; i < n; ++i)
        {
            const auto c = speakerCentreAt (i);
            const bool miked = i == mikedSpeakerOf (0) || (mic2Shown() && i == mikedSpeakerOf (1));
            g.setColour (Colours::white.withAlpha (miked ? 0.10f : 0.05f));
            g.drawEllipse (Rectangle<float> (r * 2.1f, r * 2.1f).withCentre (c), 1.0f);
            if (miked)
            {
                g.setColour (accent.withAlpha (0.5f * alpha));
                g.drawEllipse (Rectangle<float> (r * 2.28f, r * 2.28f).withCentre (c), 1.4f);
            }
            g.setColour (Colours::white.withAlpha (miked ? 0.75f : 0.3f));
            g.setFont (engraved (11.0f, 0.2f));
            g.drawText (String (i + 1), Rectangle<float> (24.0f, 14.0f).withCentre (c.translated (-r * 0.8f, -r * 0.84f)), Justification::centred);
        }
    }
}

void CabPage::paint (juce::Graphics& g)
{
    using namespace juce;
    const auto accent = EmberAmpEditor::ampAccent (amp);
    const float alpha = shownIR || ! shownOn ? 0.45f : 1.0f;

    // side panel, cabinet and speakers are drawn once per state (the mic animates over them at 60 Hz)
    const auto key = String (amp) + "|" + String (speakerCount()) + "|" + String (mikedSpeakerOf (0)) + "|" + String (mic2Shown() ? mikedSpeakerOf (1) : -1) + "|" + String (alpha) + "|" + String (roundToInt (shownCab));
    if (key != cabCacheKey) { cabCacheKey = key; cabCache = {}; }
    paintCached (*this, g, cabCache, [this, alpha, accent] (Graphics& cg) { drawCab (cg, alpha, accent); });
    const auto v = cabView.toFloat();
    const float r = speakerRadius();

    g.saveState();
    g.reduceClipRegion (cabView);   // the mic and its cable end at the cabinet's edge
    // ---- a microphone: real proportions, grille pointing into the cone, an XLR cable plugged into its end
    auto drawMic = [&] (Point<float> mp, float dist, int micType, bool grabbed)
    {
        const float D = r * (0.20f - 0.05f * dist);                  // mic diameter on screen: closer to the cone = bigger
        const auto d = Point<float> (0.55f, 0.835f);                  // the mic angles out toward you, down and to the right
        const auto nrm = Point<float> (-d.y, d.x);
        const float ang = std::atan2 (d.y, d.x) + MathConstants<float>::halfPi;
        const auto a_ = [alpha] (Colour c) { return c.withMultipliedAlpha (alpha); };
        const float grow = 1.08f;                                     // a touch of perspective: the near end is slightly bigger

        struct Seg { float len, d0, d1; Colour top, bottom; int kind; };   // kind: 0 metal, 1 grille, 2 band, 3 slots
        std::vector<Seg> segs;
        // lengths and diameters in mic diameters (D); real proportions of each type
        switch (micType)
        {
            case 1:   // ribbon (flat-sided): big grille window, then a short body
                segs = { { 2.2f, 1.15f, 1.15f, Colour (0xff2e3035), Colour (0xff060607), 1 },
                         { 0.12f, 1.15f, 1.15f, Colour (0xffc8302a), Colour (0xff6a1410), 2 },
                         { 1.9f, 1.15f, 1.0f,  Colour (0xff3a3c42), Colour (0xff09090b), 0 } };
                break;
            case 2:   // small-diaphragm condenser: a slim pencil
                segs = { { 0.9f, 0.68f, 0.68f, Colour (0xff1a1b1e), Colour (0xff060607), 1 },
                         { 0.1f, 0.7f, 0.7f,   Colour (0xff2a2b2f), Colour (0xff111214), 2 },
                         { 4.9f, 0.7f, 0.7f,   Colour (0xffeceef1), Colour (0xff6f737b), 0 } };
                break;
            case 3:   // large dynamic: a long slotted head, then a slimmer body
                segs = { { 2.1f, 1.3f, 1.3f,   Colour (0xff2c2e33), Colour (0xff050506), 3 },
                         { 0.12f, 1.0f, 1.0f,  Colour (0xff9fa3aa), Colour (0xff4a4d53), 2 },
                         { 2.9f, 0.95f, 0.8f,  Colour (0xff36383d), Colour (0xff09090a), 0 } };
                break;
            default:  // dynamic (the classic): grille, a narrow collar, a long tapered body
                segs = { { 1.35f, 1.0f, 1.0f,  Colour (0xff1a1b1e), Colour (0xff060607), 1 },
                         { 0.12f, 0.96f, 0.96f, Colour (0xffd5d8dc), Colour (0xff5a5e65), 2 },
                         { 3.5f, 0.96f, 0.72f, Colour (0xff5c5f66), Colour (0xff111215), 0 } };
                break;
        }
        // the XLR cable plugged into the end: a silver latch collar, a black barrel, a rubber boot
        const float endD = segs.back().d1;
        segs.push_back ({ 0.14f, endD * 0.92f, endD * 0.92f, Colour (0xffd9dce0), Colour (0xff50545a), 2 });
        segs.push_back ({ 1.2f, endD * 0.8f, endD * 0.74f, Colour (0xff2a2b2f), Colour (0xff050506), 0 });
        segs.push_back ({ 0.6f, endD * 0.62f, 0.3f, Colour (0xff1b1c1f), Colour (0xff050506), 0 });

        float total = 0.0f;
        for (auto& s : segs) total += s.len;
        auto persp = [&] (float x) { return 1.0f + (grow - 1.0f) * x / total; };
        auto at = [&] (float x) { return mp + d * (x * D); };          // x in mic diameters from the grille tip
        auto rad = [&] (float x, float dia) { return 0.5f * dia * D * persp (x); };
        auto ring = [&] (float x, float dia, float squash)
        {
            const float rr = rad (x, dia);
            Path p; p.addEllipse (-rr, -rr * squash, rr * 2.0f, rr * 2.0f * squash);
            p.applyTransform (AffineTransform::rotation (ang).translated (at (x)));
            return p;
        };

        // shadow on the cone under the head
        {
            const float off = 3.0f + 10.0f * dist;
            g.setGradientFill (ColourGradient (Colours::black.withAlpha ((0.55f - 0.2f * dist) * alpha), mp.x + off, mp.y + off,
                                               Colours::transparentBlack, mp.x + off + D * 1.4f, mp.y + off, true));
            g.fillEllipse (Rectangle<float> (D * 2.8f, D * 2.8f).withCentre (mp.translated (off, off)));
        }

        // the cable out of the boot, drooping down and out of the cab
        {
            const auto cEnd = at (total - 0.05f);
            Path cable;
            cable.startNewSubPath (cEnd);
            cable.cubicTo (cEnd + d * (D * 1.5f), cEnd + Point<float> (D * 1.4f, D * 4.0f), cEnd + Point<float> (D * 0.8f, D * 20.0f));
            g.setColour (a_ (Colour (0xff0e0e10)));
            g.strokePath (cable, PathStrokeType (D * 0.3f, PathStrokeType::curved, PathStrokeType::rounded));
            g.setColour (Colours::white.withAlpha (0.12f * alpha));
            g.strokePath (cable, PathStrokeType (D * 0.06f, PathStrokeType::curved, PathStrokeType::rounded), AffineTransform::translation (-D * 0.08f, 0.0f));
        }

        // rounded grille tip (pointing away, into the cone)
        {
            const auto& s0 = segs.front();
            g.setColour (a_ (s0.kind == 1 ? Colour (0xff141517) : s0.bottom));
            g.fillPath (ring (0.0f, s0.d0, s0.kind == 3 ? 0.35f : 0.55f));
        }

        float x = 0.0f;
        for (auto& s : segs)
        {
            const float x0 = x, x1 = x + s.len;
            Path p;
            p.startNewSubPath (at (x0) + nrm * rad (x0, s.d0));
            p.lineTo (at (x1) + nrm * rad (x1, s.d1));
            p.lineTo (at (x1) - nrm * rad (x1, s.d1));
            p.lineTo (at (x0) - nrm * rad (x0, s.d0));
            p.closeSubPath();
            p.addPath (ring (x1, s.d1, 0.32f));                      // the rounded far edge of this section
            const auto mid = at ((x0 + x1) * 0.5f);
            const float mr = rad ((x0 + x1) * 0.5f, (s.d0 + s.d1) * 0.5f);
            const auto lit = mid + nrm * mr, dark = mid - nrm * mr;
            ColourGradient cg (a_ (s.top.brighter (0.3f)), lit.x, lit.y, a_ (s.bottom), dark.x, dark.y, false);
            cg.addColour (0.28, a_ (s.top));
            g.setGradientFill (cg);
            g.fillPath (p);

            if (s.kind == 1 || s.kind == 3)
            {
                g.saveState();
                g.reduceClipRegion (p);
                if (s.kind == 1)   // woven mesh
                {
                    g.setColour (Colours::white.withAlpha (0.26f * alpha));
                    const auto b = p.getBounds();
                    const float step = jmax (1.8f, D * 0.11f);
                    for (float t = -b.getHeight(); t < b.getWidth() + b.getHeight(); t += step)
                    {
                        g.drawLine (b.getX() + t, b.getY(), b.getX() + t - b.getHeight(), b.getBottom(), 0.6f);
                        g.drawLine (b.getX() + t - b.getHeight(), b.getY(), b.getX() + t, b.getBottom(), 0.6f);
                    }
                }
                else               // vent slots running along the head
                {
                    g.setColour (Colours::black.withAlpha (0.75f * alpha));
                    for (int k = 0; k < 7; ++k)
                    {
                        const float xs = x0 + s.len * (0.12f + 0.11f * (float) k);
                        Path slot;
                        slot.startNewSubPath (at (xs) + nrm * rad (xs, s.d0) * 0.75f);
                        slot.lineTo (at (xs) - nrm * rad (xs, s.d0) * 0.75f);
                        g.strokePath (slot, PathStrokeType (jmax (1.0f, D * 0.07f), PathStrokeType::curved, PathStrokeType::rounded));
                    }
                }
                g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.3f * alpha), lit.x, lit.y, Colours::transparentWhite, mid.x, mid.y, false));
                g.fillPath (p);
                g.restoreState();
            }
            // a fine seam where sections meet, and a specular streak on the lit side
            g.setColour (Colours::black.withAlpha (0.45f * alpha));
            g.strokePath (ring (x0, s.d0, 0.32f), PathStrokeType (0.8f));
            if (s.kind == 0 && s.len > 0.5f)
            {
                Path spec;
                spec.startNewSubPath (at (x0 + 0.1f) + nrm * (rad (x0, s.d0) * 0.5f));
                spec.lineTo (at (x1 - 0.1f) + nrm * (rad (x1, s.d1) * 0.5f));
                const bool silver = s.top.getBrightness() > 0.7f;
                g.setColour (Colours::white.withAlpha ((silver ? 0.6f : 0.22f) * alpha));
                g.strokePath (spec, PathStrokeType (jmax (0.9f, D * 0.06f), PathStrokeType::curved, PathStrokeType::rounded));
            }
            x = x1;
        }

        if (grabbed)
        {
            g.setColour (accent.withAlpha (0.9f * alpha));
            g.drawEllipse (Rectangle<float> (D * 1.8f, D * 1.8f).withCentre (mp), 1.5f);
        }
    };

    // where each mic is drawn: it glides toward its settings (see timerCallback); further from the centre = darker
    auto drawn = [&] (int m)
    {
        const float aPos = m == 1 ? anim2Pos : animPos, aDist = m == 1 ? anim2Dist : animDist;
        const auto c = aDist < 0.0f ? speakerCentreAt (mikedSpeakerOf (m)) : (m == 1 ? anim2Centre : animCentre);
        const float pos = jlimit (0.0f, 1.0f, aPos < 0.0f ? (m == 1 ? shownPos2 : shownPos) : aPos);
        const float dist = jlimit (0.0f, 1.0f, aDist < 0.0f ? (m == 1 ? shownDist2 : shownDist) : aDist);
        const float angle = m == 1 ? micAngle2 : micAngle;
        drawMic (c + Point<float> (std::cos (angle), std::sin (angle)) * (pos * r * 0.95f), dist, roundToInt (m == 1 ? shownMic2 : shownMic), dragging && activeMic == m);
    };
    if (mic2Shown()) drawn (1);
    drawn (0);
    g.restoreState();

    if (shownIR || ! shownOn)
    {
        g.setColour (Colours::black.withAlpha (0.55f));
        g.fillRoundedRectangle (Rectangle<float> (360.0f, 40.0f).withCentre (v.getCentre()), 8.0f);
        g.setColour (Colours::white);
        g.setFont (spaced (13.0f, true, 0.2f));
        g.drawText (! shownOn ? "CAB OFF" : "USING YOUR IR INSTEAD", Rectangle<float> (360.0f, 40.0f).withCentre (v.getCentre()), Justification::centred);
    }
}

void CabPage::resized()
{
    auto r = getLocalBounds().reduced (20, 10);
    title.setBounds (r.removeFromTop (22));
    hint.setBounds (r.removeFromBottom (18));
    leftCol  = r.removeFromLeft (220);
    rightCol = r.removeFromRight (220);
    auto mid = r.reduced (18, 4);
    strip   = mid.removeFromBottom (86);
    cabView = mid.withTrimmedBottom (10);

    auto picker = [] (juce::Rectangle<int> row, juce::TextButton& prev, juce::ComboBox& box, juce::TextButton& next)
    {
        prev.setBounds (row.removeFromLeft (26).withSizeKeepingCentre (22, 22));
        next.setBounds (row.removeFromRight (26).withSizeKeepingCentre (22, 22));
        box.setBounds (row.reduced (4, 2));
    };
    auto knobPair = [] (juce::Rectangle<int> row, Knob* a, Knob* b)
    {
        if (a != nullptr) a->setBounds (row.removeFromLeft (row.getWidth() / 2).reduced (4, 0));
        if (b != nullptr) b->setBounds (row.reduced (4, 0));
    };

    // left: mic 1, and the cab on / off
    auto L = leftCol.reduced (8, 6);
    micTitle.setBounds (L.removeFromTop (18));
    picker (L.removeFromTop (32), micPrev, micBox, micNext);
    L.removeFromTop (14);
    knobPair (L.removeFromTop (118), posKnob.get(), distKnob.get());
    L.removeFromTop (22);
    cabOn.setBounds (L.removeFromTop (26).withSizeKeepingCentre (90, 26));

    // right: mic 2 (4x12 cabs)
    auto R = rightCol.reduced (8, 6);
    mic2OnButton.setBounds (R.removeFromTop (18).withSizeKeepingCentre (110, 22));
    picker (R.removeFromTop (32), mic2Prev, mic2Box, mic2Next);
    R.removeFromTop (14);
    knobPair (R.removeFromTop (118), pos2Knob.get(), dist2Knob.get());
    R.removeFromTop (8);
    auto lvl = R.removeFromTop (110);
    if (level2Knob != nullptr) level2Knob->setBounds (lvl.removeFromLeft (lvl.getWidth() / 2).reduced (4, 0));
    phase2Button.setBounds (lvl.withSizeKeepingCentre (lvl.getWidth(), 26));
    mic2Note.setBounds (R.removeFromTop (22));

    // under the cabinet: which cab, the room mic, or your own impulse response
    auto st = strip;
    auto cabCol = st.removeFromLeft (st.getWidth() * 2 / 5);
    cabTitle.setBounds (cabCol.removeFromTop (18));
    picker (cabCol.removeFromTop (32), cabPrev, cabBox, cabNext);
    if (roomKnob != nullptr) roomKnob->setBounds (st.removeFromLeft (96));
    auto irCol = st.reduced (8, 0);
    irTitle.setBounds (irCol.removeFromTop (18));
    irLabel.setBounds (irCol.removeFromTop (22));
    auto irRow = irCol.removeFromTop (28);
    loadIRButton.setBounds (irRow.removeFromLeft (irRow.getWidth() / 2 - 4));
    irRow.removeFromLeft (8);
    clearIRButton.setBounds (irRow);
}

// put the mic at a point: on the miked speaker (stopping at its edge), or - only when you click
// on another speaker - on that one
void CabPage::placeMicAt (juce::Point<float> p, bool mayChangeSpeaker)
{
    float& angle = activeMic == 1 ? micAngle2 : micAngle;
    int best = mikedSpeaker();
    // switch only for a click clearly inside another speaker's cone (not where two rims meet)
    if (mayChangeSpeaker && p.getDistanceFrom (speakerCentreAt (best)) > speakerRadius())
        for (int i = 0; i < speakerCount(); ++i)
            if (i != best && p.getDistanceFrom (speakerCentreAt (i)) < speakerRadius() * 0.9f)
                best = i;
    const auto c = speakerCentreAt (best);
    const auto d = p - c;
    if (d.getDistanceFromOrigin() > 2.0f) angle = std::atan2 (d.y, d.x);
    if (best != mikedSpeaker())
        if (auto* prm = param (idFor ("micSpeaker").toRawUTF8()))
            prm->setValueNotifyingHost (prm->convertTo0to1 ((float) (best + 1)));
    if (auto* prm = param (idFor ("micPos").toRawUTF8()))
        prm->setValueNotifyingHost (prm->convertTo0to1 (juce::jlimit (0.0f, 1.0f, d.getDistanceFromOrigin() / (speakerRadius() * 0.95f))));
    refresh();
    repaint (cabView.expanded (30));   // at the edge only the angle changes (not a setting), so redraw here
}

juce::Point<float> CabPage::micPointOf (int mic) const
{
    const float angle = mic == 1 ? micAngle2 : micAngle;
    return speakerCentreAt (mikedSpeakerOf (mic))
             + juce::Point<float> (std::cos (angle), std::sin (angle)) * (juce::jlimit (0.0f, 1.0f, value (mic == 1 ? "mic2Pos" : "micPos")) * speakerRadius() * 0.95f);
}

juce::Point<float> CabPage::micPoint() const
{
    return micPointOf (activeMic);
}

void CabPage::mouseDown (const juce::MouseEvent& e)
{
    if (shownIR || ! shownOn) return;
    bool onASpeaker = false;
    for (int i = 0; i < speakerCount(); ++i)
        onASpeaker = onASpeaker || e.position.getDistanceFrom (speakerCentreAt (i)) < speakerRadius() * 1.1f;
    if (! onASpeaker) return;
    // with both mics on the cab, grab whichever head is under the pointer; elsewhere the last one grabbed moves
    const float grab = speakerRadius() * 0.28f;
    if (mic2Shown())
    {
        const float d0 = e.position.getDistanceFrom (micPointOf (0)), d1 = e.position.getDistanceFrom (micPointOf (1));
        if (juce::jmin (d0, d1) < grab) activeMic = d1 < d0 ? 1 : 0;
    }
    else
        activeMic = 0;
    dragging = true;
    for (auto* id : { "micPos", "micSpeaker" })
        if (auto* prm = param (idFor (id).toRawUTF8())) prm->beginChangeGesture();
    // grabbing the mic itself only ever moves the mic; elsewhere, a click can pick another speaker
    const bool onMic = e.position.getDistanceFrom (micPoint()) < grab;
    placeMicAt (e.position, ! onMic);
}

void CabPage::mouseDrag (const juce::MouseEvent& e)
{
    if (! dragging) return;
    placeMicAt (e.position, false);   // dragging stays on the miked speaker
}

void CabPage::mouseUp (const juce::MouseEvent&)
{
    if (! dragging) return;
    dragging = false;
    for (auto* id : { "micPos", "micSpeaker" })
        if (auto* prm = param (idFor (id).toRawUTF8())) prm->endChangeGesture();
    repaint (cabView.expanded (30));
}

void CabPage::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    if (shownIR || ! cabView.contains (e.getPosition())) return;
    const float speed = w.isSmooth ? 0.9f : 0.45f;   // trackpads: many tiny steps; wheels: a few big ones
    // sideways (trackpad swipe, or Shift + wheel): slide the mic left / right across the whole cab
    const float sideways = e.mods.isShiftDown() ? w.deltaY : w.deltaX;
    if (std::abs (sideways) > std::abs (e.mods.isShiftDown() ? 0.0f : w.deltaY))
    {
        // slide along the line through the centre of the cone the mic is on: in toward the centre,
        // through it and out the other side (so it can never get stuck against the rim)
        float& micA = activeMic == 1 ? micAngle2 : micAngle;
        juce::Point<float> dir (std::cos (micA), std::sin (micA));
        float t = juce::jlimit (0.0f, 1.0f, value (idFor ("micPos").toRawUTF8()));
        if (dir.x < -0.001f || (std::abs (dir.x) <= 0.001f && dir.y < 0.0f)) { dir = -dir; t = -t; }   // dir points right (or down)
        t = juce::jlimit (-1.0f, 1.0f, t - sideways * speed * 1.6f);
        micA = t >= 0.0f ? std::atan2 (dir.y, dir.x) : std::atan2 (-dir.y, -dir.x);
        if (auto* prm = param (idFor ("micPos").toRawUTF8()))
        {
            prm->beginChangeGesture();
            prm->setValueNotifyingHost (prm->convertTo0to1 (std::abs (t)));
            prm->endChangeGesture();
        }
        refresh();
        repaint (cabView.expanded (30));
        return;
    }
    // up / down: closer or further (the drawn mic glides there, see timerCallback)
    const float step = speed * w.deltaY * (w.isReversed ? -1.0f : 1.0f);
    if (auto* prm = param (idFor ("micDist").toRawUTF8()))
    {
        prm->beginChangeGesture();
        prm->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, value (idFor ("micDist").toRawUTF8()) - step));
        prm->endChangeGesture();
    }
}

//==============================================================================
EqPage::EqPage (EmberAmpProcessor& p) : proc (p)
{
    const char* topIds[]   = { "eqLowCut", "eqFreq1", "eqFreq2", "eqFreq3", "eqFreq4", "eqHighCut" };
    const char* topNames[] = { "Low Cut", "Low", "Low Mid", "High Mid", "High", "High Cut" };
    for (int i = 0; i < 6; ++i)
        addAndMakeVisible (topKnobs.add (new Knob (p.apvts, topIds[i], topNames[i], Palette::accent, "amp", Palette::text, 9.5f)));
    for (int b = 0; b < 4; ++b)
        addAndMakeVisible (gainKnobs.add (new Knob (p.apvts, "eqGain" + juce::String (b + 1), "Gain", Palette::accent, "amp", Palette::text, 9.5f)));
    power.getProperties().set ("batToggle", true);
    power.getProperties().set ("topText", "ON");
    power.getProperties().set ("bottomText", "OFF");
    power.getProperties().set ("onIsTop", true);
    power.setTooltip ("Whole EQ on / off: the 4 bands and the low / high cut (after the amp and cab)");
    power.onStateChange = [this] { repaint (face.withLeft (face.getRight() - 136)); };   // pilot lamp follows the switch
    addAndMakeVisible (power);
    powerAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "eqOn", power);
    startTimerHz (60);
    refresh();
}

void EqPage::refresh()
{
    // the unit wears the faceplate of the amp you hear
    const int a = proc.getSelectedAmp();
    if (a != amp)
    {
        amp = a;
        const auto th = AmpPage::themeFor (a);
        const bool light = th.lightPanel;
        const auto ink = th.text;
        for (auto* ks : { &topKnobs, &gainKnobs })
            for (auto* k : *ks)
            {
                k->getSlider().getProperties().set ("arc", true);
                k->getSlider().setMouseDragSensitivity (400);   // a long throw: fine, fluid control over a wide range
                k->getSlider().getProperties().set ("bipolar", ks == &gainKnobs);
                k->getSlider().getProperties().set ("fromEnd", k == topKnobs.getLast());   // high cut: fills in from the top end
                setAccent (k->getSlider(), EmberAmpEditor::ampAccent (a));
                k->getSlider().getProperties().set ("lightPanel", light);
                k->getSlider().setColour (juce::Slider::textBoxTextColourId, ink);
                k->getLabel().setColour (juce::Label::textColourId, ink.withAlpha (0.85f));
                k->getSlider().repaint();
            }
        power.getProperties().set ("darkText", light);
        power.repaint();
        repaint();
    }
    // redraw the curve the moment any EQ setting moves (compared one by one: even tiny moves count)
    bool changed = false;
    int idx = 0;
    for (auto* id : { "eqOn", "eqLowCut", "eqHighCut", "eqFreq1", "eqFreq2", "eqFreq3", "eqFreq4", "eqGain1", "eqGain2", "eqGain3", "eqGain4" })
    {
        const float v = proc.apvts.getRawParameterValue (id)->load();
        if (v != shownVals[idx]) { shownVals[idx] = v; changed = true; }
        ++idx;
    }
    if (changed) repaint (curveArea.expanded (4));
}

void EqPage::paint (juce::Graphics& g)
{
    using namespace juce;
    const bool on = power.getToggleState();
    const auto accent = EmberAmpEditor::ampAccent (amp);

    // ---- response curve (skipped when only a knob below needs redrawing)
    const auto ca = curveArea.toFloat();
    if (g.clipRegionIntersects (curveArea.expanded (4)))
    {
    {
        Path bez; bez.addRoundedRectangle (ca, 8.0f);
        DropShadow (Colours::black.withAlpha (0.7f), 20, { 0, 8 }).drawForPath (g, bez);
        g.saveState();
        g.reduceClipRegion (bez);
        fillBrushed (g, ca, Colour (0xff2e3035), Colour (0xff141518), 0.02f);
        g.restoreState();
        g.setColour (Colours::white.withAlpha (0.14f));
        g.drawRoundedRectangle (ca.reduced (0.5f), 8.0f, 1.0f);
        for (auto sp : { ca.getTopLeft().translated (6.0f, 6.0f), ca.getTopRight().translated (-6.0f, 6.0f),
                         ca.getBottomLeft().translated (6.0f, -6.0f), ca.getBottomRight().translated (-6.0f, -6.0f) })
        {
            g.setGradientFill (ColourGradient (Colour (0xffc9ccd1), sp.x - 2.0f, sp.y - 2.0f, Colour (0xff4a4d53), sp.x + 2.0f, sp.y + 2.0f, false));
            g.fillEllipse (Rectangle<float> (5.0f, 5.0f).withCentre (sp));
        }
        const auto scr = ca.reduced (12.0f);
        g.setColour (Colours::black);
        g.fillRoundedRectangle (scr.expanded (1.5f), 4.0f);
        g.setGradientFill (ColourGradient (Colour (0xff101216), scr.getCentreX(), scr.getY(), Colour (0xff060708), scr.getCentreX(), scr.getBottom(), false));
        g.fillRoundedRectangle (scr, 4.0f);
    }
    auto xFor = [this] (double hz) { return xForHz (hz); };
    auto yFor = [this] (float db) { return yForDb (db); };
    const double maxHz = topHz();
    g.setFont (spaced (9.0f, false, 0.1f));
    for (double hz : { 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0 })
    {
        if (hz > maxHz * 0.95) continue;
        g.setColour (Colours::white.withAlpha (0.06f));
        g.drawVerticalLine ((int) xFor (hz), plot.getY(), plot.getBottom());
        g.setColour (Palette::muted);
        g.drawText (hz >= 1000.0 ? String ((int) (hz / 1000.0)) + "k" : String ((int) hz), Rectangle<float> (40.0f, 12.0f).withCentre ({ xFor (hz), plot.getBottom() + 8.0f }), Justification::centred);
    }
    for (float db : { -18.0f, -12.0f, -6.0f, 0.0f, 6.0f, 12.0f, 18.0f })
    {
        g.setColour (Colours::white.withAlpha (db == 0.0f ? 0.16f : 0.06f));
        g.drawHorizontalLine ((int) yFor (db), plot.getX(), plot.getRight());
        g.setColour (Palette::muted);
        g.drawText ((db > 0 ? "+" : "") + String ((int) db), Rectangle<float> (30.0f, 12.0f).withPosition (ca.getX() + 18.0f, yFor (db) - 6.0f), Justification::centredLeft);
    }
    Path curve, fill;
    double hzs[241]; float dbs[241];
    for (int i = 0; i <= 240; ++i) hzs[i] = 20.0 * std::pow (maxHz / 20.0, (double) i / 240.0);
    proc.getEqResponseCurve (hzs, dbs, 241);
    for (int i = 0; i <= 240; ++i)
    {
        const double hz = hzs[i];
        const float x = xFor (hz), y = yFor (dbs[i]);
        if (i == 0) { curve.startNewSubPath (x, y); fill.startNewSubPath (x, yFor (0.0f)); fill.lineTo (x, y); }
        else        { curve.lineTo (x, y); fill.lineTo (x, y); }
    }
    fill.lineTo (xFor (maxHz), yFor (0.0f));
    fill.closeSubPath();
    const auto curveCol = on ? accent : Palette::muted;
    g.setGradientFill (ColourGradient (curveCol.withAlpha (0.22f), 0.0f, plot.getY(), curveCol.withAlpha (0.02f), 0.0f, plot.getBottom(), false));
    g.fillPath (fill);
    if (on)
    {
        g.setColour (curveCol.withAlpha (0.18f));   // soft glow under the line
        g.strokePath (curve, PathStrokeType (7.0f, PathStrokeType::curved, PathStrokeType::rounded));
    }
    g.setColour (curveCol.withAlpha (on ? 1.0f : 0.6f));
    g.strokePath (curve, PathStrokeType (2.0f, PathStrokeType::curved, PathStrokeType::rounded));
    // band handles
    for (int b = 0; b < 4; ++b)
    {
        const auto pt = handleFor (b);
        g.setColour (Colours::black.withAlpha (0.6f));
        g.fillEllipse (Rectangle<float> (18.0f, 18.0f).withCentre (pt));
        g.setColour (b == dragBand ? Colours::white : curveCol);
        if (b == dragBand) g.fillEllipse (Rectangle<float> (16.0f, 16.0f).withCentre (pt).reduced (5.0f));
        g.drawEllipse (Rectangle<float> (16.0f, 16.0f).withCentre (pt), b == dragBand ? 2.0f : 1.5f);
        g.setFont (spaced (9.0f, true, 0.0f));
        g.drawText (String (b + 1), Rectangle<float> (14.0f, 14.0f).withCentre (pt), Justification::centred);
    }
    // cut handles: faded while parked at the ends (off), solid once dragged in
    for (int b = 4; b < 6; ++b)
    {
        const bool engaged = b == 4 ? proc.lowCutEngaged() : proc.highCutEngaged();
        const auto pt = handleFor (b);
        const auto box = Rectangle<float> (26.0f, 18.0f).withCentre (pt);
        g.setColour (Colours::black.withAlpha (0.7f));
        g.fillRoundedRectangle (box, 5.0f);
        g.setColour ((b == dragBand ? Colours::white : curveCol).withAlpha (engaged ? 1.0f : 0.45f));
        g.drawRoundedRectangle (box, 5.0f, b == dragBand ? 2.0f : 1.3f);
        g.setFont (spaced (8.5f, true, 0.05f));
        g.drawText (b == 4 ? "LC" : "HC", box, Justification::centred);
    }
    if (! on)
    {
        g.setColour (Palette::muted);
        g.setFont (spaced (11.0f, true, 0.25f));
        g.drawText ("EQ OFF", ca.reduced (24.0f, 16.0f), Justification::topRight);
    }
    // glass: fine scanlines, darker edges where the screen sits in the bezel, and a diagonal reflection
    {
        const auto scr = ca.reduced (12.0f);
        g.saveState();
        g.reduceClipRegion (scr.toNearestInt());
        g.setColour (Colours::black.withAlpha (0.16f));
        for (float y = scr.getY(); y < scr.getBottom(); y += 3.0f)
            g.drawHorizontalLine ((int) y, scr.getX(), scr.getRight());
        for (auto [x0, x1] : { std::pair<float, float> { scr.getX(), scr.getX() + 40.0f }, { scr.getRight(), scr.getRight() - 40.0f } })
        {
            g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.45f), x0, 0.0f, Colours::transparentBlack, x1, 0.0f, false));
            g.fillRect (scr);
        }
        g.setGradientFill (ColourGradient (Colours::black.withAlpha (0.55f), 0.0f, scr.getY(), Colours::transparentBlack, 0.0f, scr.getY() + 14.0f, false));
        g.fillRect (scr);
        Path glare;
        glare.startNewSubPath (scr.getX() + scr.getWidth() * 0.18f, scr.getY());
        glare.lineTo (scr.getX() + scr.getWidth() * 0.42f, scr.getY());
        glare.lineTo (scr.getX() + scr.getWidth() * 0.30f, scr.getBottom());
        glare.lineTo (scr.getX() + scr.getWidth() * 0.06f, scr.getBottom());
        glare.closeSubPath();
        g.setGradientFill (ColourGradient (Colours::white.withAlpha (0.05f), scr.getX(), scr.getY(), Colours::white.withAlpha (0.0f), scr.getX(), scr.getBottom(), false));
        g.fillPath (glare);
        g.restoreState();
    }

    }

    // ---- the rack unit (cached: knob drags repaint over it constantly)
    const auto area = unit.expanded (30);
    if (! g.clipRegionIntersects (area)) return;
    const float scale = Component::getApproximateScaleFactorForComponent (this);
    if (unitCache.isNull() || unitCacheAmp != amp)
    {
        unitCache = Image (Image::ARGB, roundToInt ((float) area.getWidth() * scale), roundToInt ((float) area.getHeight() * scale), true);
        Graphics ug (unitCache);
        ug.addTransform (AffineTransform::translation ((float) -area.getX(), (float) -area.getY()).scaled (scale));
        drawUnit (ug);
        unitCacheAmp = amp;
    }
    g.drawImage (unitCache, area.toFloat());

    // pilot lamp, drawn live so it follows the power switch at once
    const auto f = face.toFloat();
    const auto nameBox = Rectangle<float> (f.getRight() - 136.0f, f.getY(), 136.0f, f.getHeight());
    const auto lamp = nameBox.getCentre().translated (0.0f, 34.0f);
    if (on)
    {
        g.setGradientFill (ColourGradient (accent.withAlpha (0.55f), lamp.x, lamp.y, accent.withAlpha (0.0f), lamp.x + 22.0f, lamp.y, true));
        g.fillEllipse (Rectangle<float> (44.0f, 44.0f).withCentre (lamp));
    }
    g.setGradientFill (ColourGradient (Colour (0xffeceef0), lamp.x - 10.0f, lamp.y - 10.0f, Colour (0xff4c4f55), lamp.x + 10.0f, lamp.y + 10.0f, false));
    g.fillEllipse (Rectangle<float> (22.0f, 22.0f).withCentre (lamp));
    g.setGradientFill (ColourGradient (on ? accent.brighter (0.9f) : accent.darker (1.5f), lamp.x - 2.0f, lamp.y - 3.0f,
                                       on ? accent.darker (0.4f) : Colour (0xff101012), lamp.x + 7.0f, lamp.y + 7.0f, true));
    g.fillEllipse (Rectangle<float> (15.0f, 15.0f).withCentre (lamp));
    g.setColour (Colours::white.withAlpha (on ? 0.8f : 0.3f));
    g.fillEllipse (Rectangle<float> (4.0f, 3.0f).withCentre (lamp.translated (-2.5f, -3.0f)));
}

void EqPage::drawUnit (juce::Graphics& g)
{
    using namespace juce;
    const auto th = AmpPage::themeFor (jmax (0, amp));
    const bool light = th.lightPanel;
    const auto ink = th.text;
    auto u = unit.toFloat();
    Path whole; whole.addRoundedRectangle (u, 4.0f);
    DropShadow (Colours::black.withAlpha (0.75f), 28, { 0, 12 }).drawForPath (g, whole);
    // the steel box behind the front panel, showing below it
    const auto box = u.reduced (40.0f, 0.0f).withTop (u.getBottom() - 4.0f).withHeight (12.0f);
    g.setGradientFill (ColourGradient (Colour (0xff2a2b2f), box.getX(), box.getY(), Colour (0xff09090a), box.getX(), box.getBottom(), false));
    g.fillRect (box);

    // rack ears with slotted holes
    for (auto ear : { u.withWidth (34.0f), u.withLeft (u.getRight() - 34.0f) })
    {
        fillBrushed (g, ear, Colour (0xff3c3e44), Colour (0xff17181b), 0.03f);
        g.setColour (Colours::black.withAlpha (0.6f));
        g.drawRect (ear, 1.0f);
        for (float fy : { 0.2f, 0.8f })
        {
            const auto slot = Rectangle<float> (16.0f, 8.0f).withCentre ({ ear.getCentreX(), ear.getY() + ear.getHeight() * fy });
            g.setColour (Colour (0xff050506));
            g.fillRoundedRectangle (slot, 4.0f);
            g.setColour (Colours::white.withAlpha (0.12f));
            g.drawHorizontalLine ((int) slot.getBottom(), slot.getX() + 3.0f, slot.getRight() - 3.0f);
            // rack screw with a washer
            const auto sc = slot.getCentre().translated (-2.0f, 0.0f);
            g.setColour (Colours::black.withAlpha (0.5f));
            g.fillEllipse (Rectangle<float> (14.0f, 14.0f).withCentre (sc.translated (0.5f, 1.5f)));
            g.setGradientFill (ColourGradient (Colour (0xffd5d8dc), sc.x - 6.0f, sc.y - 6.0f, Colour (0xff5d6168), sc.x + 6.0f, sc.y + 6.0f, false));
            g.fillEllipse (Rectangle<float> (13.0f, 13.0f).withCentre (sc));
            g.setGradientFill (ColourGradient (Colour (0xfff0f1f3), sc.x - 4.0f, sc.y - 4.0f, Colour (0xff7a7e85), sc.x + 4.0f, sc.y + 4.0f, false));
            g.fillEllipse (Rectangle<float> (9.0f, 9.0f).withCentre (sc));
            g.setColour (Colours::black.withAlpha (0.6f));
            g.drawLine (sc.x - 3.0f, sc.y, sc.x + 3.0f, sc.y, 1.1f);
            g.drawLine (sc.x, sc.y - 3.0f, sc.x, sc.y + 3.0f, 1.1f);
        }
    }

    // the faceplate, in the live amp's finish
    const auto pl = u.reduced (34.0f, 0.0f);
    fillBrushed (g, pl, th.panelTop, th.panelBottom, light ? 0.045f : 0.02f);
    g.setGradientFill (ColourGradient (Colours::white.withAlpha (light ? 0.10f : 0.03f), pl.getX(), pl.getY(), Colours::black.withAlpha (light ? 0.14f : 0.25f), pl.getX(), pl.getBottom(), false));
    g.fillRect (pl);
    // key light from the top left, falling off across the plate
    g.setGradientFill (ColourGradient (Colours::white.withAlpha (light ? 0.10f : 0.04f), pl.getX(), pl.getY(), Colours::transparentWhite, pl.getX() + pl.getWidth() * 0.6f, pl.getBottom(), false));
    g.fillRect (pl);
    g.setGradientFill (ColourGradient (Colours::transparentBlack, pl.getRight() - pl.getWidth() * 0.25f, pl.getCentreY(), Colours::black.withAlpha (0.18f), pl.getRight(), pl.getCentreY(), false));
    g.fillRect (pl);
    g.setColour (Colours::white.withAlpha (light ? 0.7f : 0.1f));
    g.drawHorizontalLine ((int) pl.getY() + 1, pl.getX(), pl.getRight());
    g.setColour (Colours::black.withAlpha (0.5f));
    g.drawHorizontalLine ((int) pl.getBottom() - 1, pl.getX(), pl.getRight());
    for (auto sp : { pl.getTopLeft().translated (12.0f, 12.0f), pl.getTopRight().translated (-12.0f, 12.0f),
                     pl.getBottomLeft().translated (12.0f, -12.0f), pl.getBottomRight().translated (-12.0f, -12.0f) })
    {
        g.setColour (Colours::black.withAlpha (0.35f));
        g.fillEllipse (Rectangle<float> (8.0f, 8.0f).withCentre (sp.translated (0.0f, 0.8f)));
        g.setGradientFill (ColourGradient (Colour (0xffe4e6e9), sp.x - 3.0f, sp.y - 3.0f, Colour (0xff6f737a), sp.x + 3.0f, sp.y + 3.0f, false));
        g.fillEllipse (Rectangle<float> (7.0f, 7.0f).withCentre (sp));
        g.setColour (Colours::black.withAlpha (0.55f));
        g.drawLine (sp.x - 2.2f, sp.y + 1.0f, sp.x + 2.2f, sp.y - 1.0f, 0.9f);
        g.drawLine (sp.x - 1.0f, sp.y - 2.2f, sp.x + 1.0f, sp.y + 2.2f, 0.9f);
    }

    // printed section rules: power | bands | name
    const auto f = face.toFloat();
    g.setColour (ink.withAlpha (0.25f));
    for (float x : { f.getX() + 106.0f, f.getRight() - 136.0f })
        g.drawVerticalLine ((int) x, f.getY() + 12.0f, f.getBottom() - 12.0f);
    g.setFont (engraved (9.0f, 0.3f));
    g.setColour (ink.withAlpha (0.75f));
    g.drawText ("POWER", Rectangle<float> (f.getX(), f.getCentreY() - 52.0f, 106.0f, 12.0f), Justification::centred);

    // engraved name and the pilot lamp
    const auto nameBox = Rectangle<float> (f.getRight() - 136.0f, f.getY(), 136.0f, f.getHeight());
    g.setFont (engraved (22.0f, 0.12f));
    g.setColour (Colours::white.withAlpha (light ? 0.7f : 0.18f));
    g.drawText ("EMBER", nameBox.withHeight (28.0f).withCentre (nameBox.getCentre().translated (0.0f, -15.0f)).translated (0.0f, 1.0f), Justification::centred);
    g.setColour (ink.withAlpha (0.9f));
    g.drawText ("EMBER", nameBox.withHeight (28.0f).withCentre (nameBox.getCentre().translated (0.0f, -15.0f)), Justification::centred);
    g.setFont (engraved (9.0f, 0.3f));
    g.setColour (ink.withAlpha (0.7f));
    g.drawText ("4-BAND EQUALIZER", nameBox.withHeight (12.0f).withCentre (nameBox.getCentre().translated (0.0f, 6.0f)), Justification::centred);
}

// the graph runs from 20 Hz to the top of what your audio device carries (20 kHz at 44.1 / 48 kHz)
double EqPage::topHz() const             { return juce::jmin (20000.0, 0.49 * (proc.getSampleRate() > 0 ? proc.getSampleRate() : 48000.0)); }
float EqPage::xForHz (double hz) const   { return plot.getX() + plot.getWidth() * (float) (std::log (juce::jmax (20.0, hz) / 20.0) / std::log (topHz() / 20.0)); }
double EqPage::hzForX (float x) const    { return 20.0 * std::pow (topHz() / 20.0, (double) juce::jlimit (0.0f, 1.0f, (x - plot.getX()) / plot.getWidth())); }
float EqPage::yForDb (float db) const    { return juce::jmap (juce::jlimit (-21.0f, 21.0f, db), 21.0f, -21.0f, plot.getY(), plot.getBottom()); }
float EqPage::dbForY (float y) const     { return juce::jmap (y, plot.getY(), plot.getBottom(), 21.0f, -21.0f); }

// each band's handle sits on its own gain at its frequency; the cut handles ride along the bottom
juce::Point<float> EqPage::handleFor (int b) const
{
    if (b >= 4)
    {
        // on the curve, at the cut's corner (-3 dB); parked at the end of the line while off
        const double hz = juce::jlimit (20.0, topHz(), (double) proc.apvts.getRawParameterValue (b == 4 ? "eqLowCut" : "eqHighCut")->load());
        return { xForHz (hz), yForDb (proc.getEqResponseDb (hz)) };
    }
    const auto n = juce::String (b + 1);
    return { xForHz (proc.apvts.getRawParameterValue ("eqFreq" + n)->load()), yForDb (proc.apvts.getRawParameterValue ("eqGain" + n)->load()) };
}

void EqPage::mouseDown (const juce::MouseEvent& e)
{
    if (! curveArea.contains (e.getPosition())) return;
    // grab the nearest handle (or, if none is close, the band whose range the click is in)
    float best = 1.0e9f;
    dragBand = -1;
    for (int b = 0; b < 6; ++b)
    {
        const float d = e.position.getDistanceFrom (handleFor (b)) * (b >= 4 ? 0.8f : 1.0f);   // cuts are easy to grab
        if (d < best) { best = d; dragBand = b; }
    }
    // (no handle near the click: the nearest one comes to you)
    if (dragBand < 0) return;
    if (dragBand >= 4) { if (auto* prm = proc.apvts.getParameter (dragBand == 4 ? "eqLowCut" : "eqHighCut")) prm->beginChangeGesture(); }
    else
        for (auto* id : { "eqFreq", "eqGain" })
            if (auto* prm = proc.apvts.getParameter (id + juce::String (dragBand + 1))) prm->beginChangeGesture();
    if (auto* on = proc.apvts.getParameter ("eqOn"); on != nullptr && on->getValue() < 0.5f)
        on->setValueNotifyingHost (1.0f);   // touching the graph switches the EQ on
    mouseDrag (e);
}

void EqPage::mouseDrag (const juce::MouseEvent& e)
{
    if (dragBand < 0) return;
    if (dragBand >= 4)
    {
        // drag a cut in from its end to switch it on; back to the end = off
        if (auto* f = proc.apvts.getParameter (dragBand == 4 ? "eqLowCut" : "eqHighCut"))
        {
            double hz = juce::jlimit (20.0, topHz(), hzForX (e.position.x));
            if (dragBand == 5 && hz >= 0.98 * topHz()) hz = 20000.0;   // parked at the top = off
            f->setValueNotifyingHost (f->convertTo0to1 ((float) hz));
        }
        refresh();
        return;
    }
    const auto n = juce::String (dragBand + 1);
    if (auto* f = proc.apvts.getParameter ("eqFreq" + n))
        f->setValueNotifyingHost (f->convertTo0to1 ((float) juce::jlimit (20.0, juce::jmin (20000.0, topHz()), hzForX (e.position.x))));
    if (auto* gn = proc.apvts.getParameter ("eqGain" + n))
        gn->setValueNotifyingHost (gn->convertTo0to1 (juce::jlimit (-EmberAmpProcessor::eqMaxGainDb, EmberAmpProcessor::eqMaxGainDb, dbForY (e.position.y))));
    refresh();
}

void EqPage::mouseUp (const juce::MouseEvent&)
{
    if (dragBand < 0) return;
    if (dragBand >= 4) { if (auto* prm = proc.apvts.getParameter (dragBand == 4 ? "eqLowCut" : "eqHighCut")) prm->endChangeGesture(); }
    else
        for (auto* id : { "eqFreq", "eqGain" })
            if (auto* prm = proc.apvts.getParameter (id + juce::String (dragBand + 1))) prm->endChangeGesture();
    dragBand = -1;
    repaint (curveArea.expanded (4));
}

void EqPage::mouseDoubleClick (const juce::MouseEvent& e)
{
    for (int b = 4; b < 6; ++b)   // double-click a cut: off
        if (e.position.getDistanceFrom (handleFor (b)) < 16.0f)
            if (auto* f = proc.apvts.getParameter (b == 4 ? "eqLowCut" : "eqHighCut"))
                f->setValueNotifyingHost (f->convertTo0to1 (b == 4 ? 20.0f : 20000.0f));
    for (int b = 0; b < 4; ++b)
        if (e.position.getDistanceFrom (handleFor (b)) < 16.0f)
            if (auto* gn = proc.apvts.getParameter ("eqGain" + juce::String (b + 1)))
                gn->setValueNotifyingHost (gn->convertTo0to1 (0.0f));   // double-click a handle: back to 0 dB
    refresh();
}

void EqPage::resized()
{
    auto r = getLocalBounds().reduced (40, 10);
    curveArea = r.removeFromTop (juce::jmin (200, r.getHeight() / 3));
    plot = curveArea.toFloat().reduced (48.0f, 26.0f);
    r.removeFromTop (30);
    unit = r.withSizeKeepingCentre (juce::jmin (r.getWidth(), 1040), juce::jmin (r.getHeight() - 24, 300));
    face = unit.reduced (46, 20);
    unitCache = {};

    auto inner = face.reduced (10, 10);
    power.setBounds (inner.removeFromLeft (96).withSizeKeepingCentre (84, 56));
    inner.removeFromRight (130);
    const int colW = inner.getWidth() / 6;
    auto topRow = inner.removeFromTop (inner.getHeight() / 2);
    for (int i = 0; i < 6; ++i)
        topKnobs[i]->setBounds (topRow.withX (inner.getX() + i * colW).withWidth (colW).reduced (6, 2));
    // big gain knobs, each under its band's frequency knob; the cut switches under the cut knobs
    for (int b = 0; b < 4; ++b)
        gainKnobs[b]->setBounds (inner.withX (inner.getX() + (b + 1) * colW).withWidth (colW).reduced (2, 0));

}

//==============================================================================
EmberAmpEditor::EmberAmpEditor (EmberAmpProcessor& p)
    : AudioProcessorEditor (p), proc (p),
      inputKnob     (p.apvts, "input",  "Input",     juce::Colours::white, "ring", Palette::text, 13.0f),
      gateKnob      (p.apvts, "gate",   "",          juce::Colours::white, "ring", Palette::text, 13.0f),
      transposeKnob (p.apvts, "pitch",  "",          juce::Colours::white, "ring", Palette::text, 13.0f),
      outputKnob    (p.apvts, "master", "Output",    juce::Colours::white, "ring", Palette::text, 13.0f),
      pedalsPage (p)
{
    setLookAndFeel (&lnf);

    // ---- navigation
    const char* tabNames[] = { "PEDALS", "CLEAN", "CRUNCH", "DISTORTION", "SOLO", "CAB", "EQ" };
    for (int i = 0; i < 3 + EmberAmpProcessor::numAmps; ++i)
    {
        auto& t = tabs[i];
        t.setButtonText (tabNames[i]);
        t.getProperties().set ("tab", true);
        t.getProperties().set ("icon", i == 0 ? "pedal" : i == cabPageIndex ? "cab" : i == eqPageIndex ? "eq" : "amp");
        setAccent (t, i == 0 || i >= cabPageIndex ? Palette::accent : ampAccent (i - 1));
        t.onClick = [this, i] { showPage (i); };
        addAndMakeVisible (t);
    }

    // ---- pages
    addChildComponent (pedalsPage);
    for (int a = 0; a < EmberAmpProcessor::numAmps; ++a)
    {
        ampPages[a] = std::make_unique<AmpPage> (*this, p, a);
        addChildComponent (*ampPages[a]);
    }
    cabPage = std::make_unique<CabPage> (*this, p);
    addChildComponent (*cabPage);
    eqPage = std::make_unique<EqPage> (p);
    addChildComponent (*eqPage);

    // ---- top control strip
    for (auto* c : std::initializer_list<juce::Component*> { &inMeter, &outMeter, &inputKnob, &gateKnob, &transposeKnob, &outputKnob,
                                                             &gateSwitch, &transposeSwitch, &dynamicsSwitch })
        addAndMakeVisible (c);
    gateSwitchAtt      = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "gateOn", gateSwitch);
    transposeSwitchAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "pitchOn", transposeSwitch);
    dynamicsAtt        = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "dynamics", dynamicsSwitch);
    dynamicsSwitch.setTooltip ("On: the amp follows how hard you pick and your guitar's volume knob");
    transposeSwitch.setTooltip ("Pitch shifter (same as the Pitch pedal)");
    gateSwitch.setTooltip ("Noise gate (same as the Gate pedal)");

    // stereo / mono and the doubler
    monoSwitch.getProperties().set ("vswitch", true);
    monoSwitch.getProperties().set ("topText", "STEREO");
    monoSwitch.getProperties().set ("bottomText", "MONO");
    monoSwitch.getProperties().set ("onIsTop", false);
    monoSwitch.setTooltip ("Stereo: the doubler, chorus, delay and reverb spread wide.  Mono: everything in the centre");
    doublerSwitch.getProperties().set ("vswitch", true);
    doublerSwitch.getProperties().set ("topText", "ON");
    doublerSwitch.getProperties().set ("bottomText", "OFF");
    doublerSwitch.getProperties().set ("onIsTop", true);
    doublerSwitch.setTooltip ("Doubler: a second take on the right side, for a wide double-tracked sound");
    dynamicsSwitch.getProperties().set ("vswitch", true);
    dynamicsSwitch.getProperties().set ("topText", "ON");
    dynamicsSwitch.getProperties().set ("bottomText", "OFF");
    dynamicsSwitch.getProperties().set ("onIsTop", true);
    for (auto* b : { &monoSwitch, &doublerSwitch }) addAndMakeVisible (b);
    monoAtt    = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "monoOut", monoSwitch);
    doublerAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "doublerOn", doublerSwitch);
    spreadKnob = std::make_unique<Knob> (p.apvts, "doublerSpread", "Spread", juce::Colours::white, "ring", Palette::text, 9.5f);
    addAndMakeVisible (*spreadKnob);

    // presets: icons, arrows
    prevPreset.getProperties().set ("iconOnly", "left");
    nextPreset.getProperties().set ("iconOnly", "right");
    savePresetButton.getProperties().set ("iconOnly", "save");
    presetDeleteIcon.getProperties().set ("iconOnly", "trash");
    presetImportIcon.getProperties().set ("iconOnly", "import");
    presetSearchIcon.getProperties().set ("iconOnly", "search");
    savePresetButton.setTooltip ("Save as a new preset");
    presetDeleteIcon.setTooltip ("Delete this preset (your own presets only)");
    presetImportIcon.setTooltip ("Import a preset file");
    presetSearchIcon.setTooltip ("Browse all presets");
    prevPreset.setTooltip ("Previous preset");
    nextPreset.setTooltip ("Next preset");
    presetDeleteIcon.onClick = [this] { deleteCurrentPreset(); };
    presetImportIcon.onClick = [this] { importPreset(); };
    presetSearchIcon.onClick = [this] { presetBox.showPopup(); };
    for (auto* b : { &prevPreset, &nextPreset, &savePresetButton, &presetDeleteIcon, &presetImportIcon, &presetSearchIcon })
    {
        b->setButtonText ({});
        addAndMakeVisible (b);
    }
    prevPreset.onClick = [this] { stepPreset (-1); };
    nextPreset.onClick = [this] { stepPreset (+1); };
    savePresetButton.onClick = [this] { askToSavePreset(); };
    presetBox.onChange = [this] { presetChosen(); };
    addAndMakeVisible (presetBox);
    rebuildPresetMenu();

    // ---- status bar
    addAndMakeVisible (tuner);
    muteButton.setClickingTogglesState (true);
    muteButton.getProperties().set ("danger", true);
    muteAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (p.apvts, "inputMute", muteButton);
    addAndMakeVisible (muteButton);

   #if JucePlugin_Build_Standalone
    // In the standalone app, take over JUCE's own "input muted to avoid feedback" switch so
    // the mute button is the one place to mute/unmute. Its first-launch safety mute carries over.
    if (p.wrapperType == juce::AudioProcessor::wrapperType_Standalone)
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
        {
            auto& wrapperMute = holder->getMuteInputValue();
            // the app always opens with the input muted: unmute when you're ready to play
            if (auto* param = p.apvts.getParameter ("inputMute"))
                param->setValueNotifyingHost (1.0f);
            wrapperMute.setValue (false);

            isStandalone = true;
            holder->deviceManager.addChangeListener (this);

            if (auto* settings = holder->settings.get())
            {
               #if JUCE_WINDOWS
                // until it has switched once (an interface plugged in later still counts); after that, your pick stays
                if (! settings->getBoolValue ("emberWinAsio", false) && useAsioDriver (holder->deviceManager))
                {
                    settings->setValue ("emberWinAsio", true);
                    settings->setValue ("emberWinLowLatencyMode", true);
                    PreferredAudio::record (holder->deviceManager, *settings, true);
                }
                if (! settings->getBoolValue ("emberWinLowLatencyMode", false))   // once: later picks in Audio Settings stay yours
                {
                    settings->setValue ("emberWinLowLatencyMode", true);
                    if (useLowLatencyWindowsAudio (holder->deviceManager))
                        PreferredAudio::record (holder->deviceManager, *settings, true);   // so restore() doesn't bring back the old buffer
                }
               #endif
                if (! settings->getBoolValue ("emberLowLatencyApplied", false))
                {
                    applyLowLatencyBuffer (holder->deviceManager, 64);
                    settings->setValue ("emberLowLatencyApplied", true);
                }
                if (! PreferredAudio::restore (holder->deviceManager, *settings))
                    PreferredAudio::record (holder->deviceManager, *settings, false);
            }

            bufferBox.setTooltip ("Audio buffer size - lower = less delay, higher = fewer dropouts");
            // pick a common size from the list, or type any number: it snaps to the nearest size the device offers
            bufferBox.setEditableText (true);
            bufferBox.setTooltip ("Audio buffer size: pick one, or click and type any number (lower = less delay, higher = fewer dropouts)");
            bufferBox.onChange = [this]
            {
                if (auto* dm = getStandaloneDeviceManager())
                {
                    auto* dev = dm->getCurrentAudioDevice();
                    if (dev == nullptr) return;
                    int wanted = bufferBox.getSelectedId();
                    if (wanted <= 0)
                        wanted = bufferBox.getText().retainCharacters ("0123456789").getIntValue();
                    if (wanted <= 0) { lastDeviceKey.clear(); refreshLatencyUI(); return; }
                    int best = dev->getCurrentBufferSizeSamples(), bestDiff = 1 << 30;
                    for (int s : dev->getAvailableBufferSizes())
                        if (std::abs (s - wanted) < bestDiff) { bestDiff = std::abs (s - wanted); best = s; }
                    if (best == dev->getCurrentBufferSizeSamples()) { lastDeviceKey.clear(); refreshLatencyUI(); return; }
                    auto setup = dm->getAudioDeviceSetup();
                    setup.bufferSize = best;
                    userChangedAudio = true;
                    dm->setAudioDeviceSetup (setup, true);
                    lastDeviceKey.clear();
                    refreshLatencyUI();
                }
            };
            addAndMakeVisible (bufferBox);

            // which input on your interface the guitar is plugged into (1-6)
            inputChannelBox.setTooltip ("Which input on your audio interface your guitar is plugged into");
            inputChannelBox.onChange = [this]
            {
                const int ch = inputChannelBox.getSelectedId() - 1;
                if (auto* dm = getStandaloneDeviceManager(); dm != nullptr && ch >= 0)
                {
                    auto setup = dm->getAudioDeviceSetup();
                    setup.inputChannels.clear();
                    setup.inputChannels.setBit (ch);            // only this input feeds the amp
                    setup.useDefaultInputChannels = false;
                    userChangedAudio = true;                    // saved as your choice
                    dm->setAudioDeviceSetup (setup, true);
                    lastDeviceKey.clear();
                    refreshLatencyUI();
                }
            };
            addAndMakeVisible (inputChannelBox);

            latencyLabel.setFont (spaced (12.0f, true, 0.1f));
            latencyLabel.setMinimumHorizontalScale (0.75f);
            addAndMakeVisible (latencyLabel);
            refreshLatencyUI();

            // Stream: a second copy of the sound (plus an optional mic) for Discord & co.
            stream = std::make_unique<StreamOutput> (p);
            setAccent (streamSwitch, juce::Colour (0xff7f8cff));
            streamSwitch.setTooltip ("Send Ember Amp (and your mic) to Discord, OBS or Zoom through a virtual cable");
            streamSwitch.onClick = [this]
            {
                streamWanted = streamSwitch.getToggleState();
                if (streamWanted) startStream (true);
                else              stopStream();
                saveStreamSettings();
            };
            addAndMakeVisible (streamSwitch);
            streamMoreButton.setButtonText ("...");
            streamMoreButton.setTooltip ("Stream settings");
            streamMoreButton.onClick = [this] { showStreamPanel(); };
            addAndMakeVisible (streamMoreButton);

            settingsButton.setTooltip ("Audio settings: your interface, inputs and outputs");
            settingsButton.onClick = [this]
            {
                juce::PopupMenu m;
                m.addItem ("Audio Settings...", [] { if (auto* h = juce::StandalonePluginHolder::getInstance()) h->showAudioSettingsDialog(); });
                m.addSeparator();
                m.addItem ("Save Current State...", [] { if (auto* h = juce::StandalonePluginHolder::getInstance()) h->askUserToSaveState(); });
                m.addItem ("Load a Saved State...", [] { if (auto* h = juce::StandalonePluginHolder::getInstance()) h->askUserToLoadState(); });
                m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (settingsButton));
            };
            addAndMakeVisible (settingsButton);
            if (auto* settings = holder->settings.get())
            {
                stream->guitarGain = juce::Decibels::decibelsToGain ((float) settings->getDoubleValue ("emberStreamGuitarDb", 0.0));
                stream->micGain    = juce::Decibels::decibelsToGain ((float) settings->getDoubleValue ("emberStreamMicDb", 0.0));
                streamWanted = settings->getBoolValue ("emberStreamOn", false);
            }
            if (streamWanted) startStream (false);
            streamSwitch.setToggleState (streamWanted, juce::dontSendNotification);
        }
   #endif

    updateMuteButton();
    setWantsKeyboardFocus (true);

    pitchBuffer.resize (4096);
    logo = juce::ImageCache::getFromMemory (BinaryData::logo_png, BinaryData::logo_pngSize);

    setSize (1200, 800);
    showPage (1 + proc.getSelectedAmp());
    startTimerHz (30);
}

EmberAmpEditor::~EmberAmpEditor()
{
    stopTimer();
    stream.reset();
   #if JucePlugin_Build_Standalone
    if (isStandalone)
        if (auto* dm = getStandaloneDeviceManager())
            dm->removeChangeListener (this);
   #endif
    setLookAndFeel (nullptr);
}

//==============================================================================
void EmberAmpEditor::showPage (int page)
{
    currentPage = juce::jlimit (0, (int) eqPageIndex, page);
    pedalsPage.setVisible (currentPage == 0);
    for (int a = 0; a < EmberAmpProcessor::numAmps; ++a)
        ampPages[a]->setVisible (currentPage == a + 1);
    cabPage->setVisible (currentPage == cabPageIndex);
    eqPage->setVisible (currentPage == eqPageIndex);
    if (currentPage == eqPageIndex) eqPage->refresh();
    if (currentPage == cabPageIndex) cabPage->refresh();

    // opening another amp's page makes it the amp you hear, starting on its preset 1
    if (isAmpPage() && proc.getSelectedAmp() != currentPage - 1)
    {
        proc.setCurrentProgram ((currentPage - 1) * EmberAmpProcessor::presetsPerAmp);
        presetsChanged();
    }

    for (int i = 0; i < 3 + EmberAmpProcessor::numAmps; ++i)
        tabs[i].setToggleState (i == currentPage, juce::dontSendNotification);
    repaint();
}

void EmberAmpEditor::presetsChanged()
{
    rebuildPresetMenu();
    for (auto& page : ampPages) page->refresh();
    pedalsPage.refresh();
    cabPage->refresh();
    if (isAmpPage() && proc.getSelectedAmp() != currentPage - 1)
        showPage (1 + proc.getSelectedAmp());
}

//==============================================================================
void EmberAmpEditor::changeListenerCallback (juce::ChangeBroadcaster*)
{
   #if JucePlugin_Build_Standalone
    // The audio settings window is modal, so a change made while any modal window is open is yours.
    const bool userChoice = userChangedAudio || juce::ModalComponentManager::getInstance()->getNumModalComponents() > 0;
    userChangedAudio = false;
    if (auto* holder = juce::StandalonePluginHolder::getInstance())
        if (auto* settings = holder->settings.get())
            PreferredAudio::record (holder->deviceManager, *settings, userChoice);
   #endif
    saveStandaloneState (true);
    lastDeviceKey.clear();
    refreshLatencyUI();

    // your interface changed (rate, input...): reopen the stream to match
    if (streamWanted)
        startStream (false);
}

void EmberAmpEditor::saveStandaloneState (bool includeDevice)
{
   #if JucePlugin_Build_Standalone
    if (auto* holder = juce::StandalonePluginHolder::getInstance())
    {
        if (includeDevice)
            holder->saveAudioDeviceState();
        // the sound itself is NOT kept between launches: only saved presets are
        if (auto* file = dynamic_cast<juce::PropertiesFile*> (holder->settings.get()))
            file->saveIfNeeded();
    }
   #else
    juce::ignoreUnused (includeDevice);
   #endif
}

//==============================================================================
void EmberAmpEditor::paint (juce::Graphics& g)
{
    using namespace juce;

    // dark studio: charcoal with a soft pool of light and a faint violet haze behind the amp (rendered once per size)
    if (starfield.getWidth() != getWidth() || starfield.getHeight() != getHeight())
    {
        starfield = Image (Image::RGB, jmax (1, getWidth()), jmax (1, getHeight()), false);
        Graphics sg (starfield);
        const auto sb = starfield.getBounds().toFloat();
        ColourGradient room (Colour (0xff1c1b21), sb.getCentreX(), sb.getHeight() * 0.48f, Colour (0xff050506), sb.getRight(), sb.getBottom(), true);
        room.addColour (0.55, Colour (0xff0d0d10));
        sg.setGradientFill (room);
        sg.fillAll();
        sg.setGradientFill (ColourGradient (Colour (0xff7b5cff).withAlpha (0.09f), sb.getCentreX(), sb.getHeight() * 0.5f,
                                            Colour (0xff7b5cff).withAlpha (0.0f), sb.getCentreX() + sb.getWidth() * 0.45f, sb.getHeight() * 0.5f, true));
        sg.fillAll();
        Path all; all.addRectangle (sb);
        fillTextured (sg, all, tolexTexture(), 0.35f);
    }
    g.drawImageAt (starfield, 0, 0);

    // logo (top-left)
    if (logo.isValid())
        g.drawImage (logo, Rectangle<float> (18.0f, 14.0f, 32.0f, 32.0f), RectanglePlacement::centred);
    g.setColour (Palette::text);
    g.setFont (spaced (15.0f, true, 0.30f));
    g.drawText ("EMBER", 56, 14, 120, 32, Justification::centredLeft);

    // dividers in the control strip
    g.setColour (Colours::white.withAlpha (0.10f));
    for (auto& d : dividers)
        g.fillRect (d);

    // headings: MODE, DOUBLER (with rules either side, spanning the switch and Spread), PRESETS, DYNAMICS
    g.setFont (spaced (12.0f, true, 0.12f));
    g.setColour (Palette::text);
    for (auto [area, text] : { std::pair<juce::Rectangle<int>, const char*> { modeHead, "MODE" }, { presetsHead, "PRESETS" }, { dynamicsHead, "DYNAMICS" } })
        g.drawText (text, area, Justification::centred);
    {
        const auto hd = doublerHead.toFloat();
        const float tw = (float) GlyphArrangement::getStringWidthInt (spaced (12.0f, true, 0.12f), "DOUBLER") + 16.0f;
        g.drawText ("DOUBLER", hd, Justification::centred);
        g.setColour (Colours::white.withAlpha (0.4f));
        g.drawHorizontalLine ((int) hd.getCentreY(), hd.getX() + 4.0f, hd.getCentreX() - tw * 0.5f);
        g.drawHorizontalLine ((int) hd.getCentreY(), hd.getCentreX() + tw * 0.5f, hd.getRight() - 4.0f);
    }

    // status bar
    const auto sb = statusArea.toFloat();
    g.setColour (Colour (0xff050506));
    g.fillRect (sb);
    g.setColour (Colours::white.withAlpha (0.07f));
    g.drawHorizontalLine ((int) sb.getY(), sb.getX(), sb.getRight());
    g.setColour (Palette::muted);
    g.setFont (spaced (11.0f, false, 0.25f));
    g.drawText ("EMBER AUDIO", sb.withTrimmedRight (20.0f), Justification::centredRight);
}

void EmberAmpEditor::paintOverChildren (juce::Graphics& g)
{
    if (! dragHover) return;
    const int amp = isAmpPage() ? currentPage - 1 : proc.getSelectedAmp();
    auto r = getLocalBounds().toFloat().reduced (6.0f);
    g.setColour (Palette::bg.withAlpha (0.82f));
    g.fillRoundedRectangle (r, 12.0f);
    g.setColour (ampAccent (amp));
    g.drawRoundedRectangle (r, 12.0f, 3.0f);
    g.setFont (juce::FontOptions (24.0f, juce::Font::bold));
    g.drawText ("Drop to load IR into the " + EmberAmpProcessor::ampName (amp) + " amp's cab", r, juce::Justification::centred);
}

void EmberAmpEditor::resized()
{
    auto area = getLocalBounds();

    // ---- navigation
    auto nav = area.removeFromTop (62);
    const int tabW = 84;
    auto tabRow = nav.withSizeKeepingCentre (tabW * (int) std::size (tabs), 54).translated (0, 4);
    for (auto& t : tabs)
        t.setBounds (tabRow.removeFromLeft (tabW));

    // ---- control strip:  INPUT | GATE  TRANSPOSE | MODE | DOUBLER | PRESETS | DYNAMICS | OUTPUT
    auto strip = area.removeFromTop (124).reduced (20, 6);
    dividers.clear();
    inMeter.setBounds (strip.removeFromLeft (6).reduced (0, 8));
    strip.removeFromLeft (8);
    inputKnob.setBounds (strip.removeFromLeft (100));
    strip.removeFromLeft (8);
    dividers.push_back (strip.removeFromLeft (1).reduced (0, 14));
    strip.removeFromLeft (8);
    {
        auto col = strip.removeFromLeft (92);
        gateSwitch.setBounds (col.removeFromTop (22).withSizeKeepingCentre (92, 22));
        gateKnob.setBounds (col.translated (0, -18).withTrimmedBottom (-18));
    }
    strip.removeFromLeft (2);
    {
        auto col = strip.removeFromLeft (136);
        transposeSwitch.setBounds (col.removeFromTop (22).withSizeKeepingCentre (136, 22));
        transposeKnob.setBounds (col.translated (0, -18).withTrimmedBottom (-18).withSizeKeepingCentre (100, col.getHeight() + 18));
    }
    strip.removeFromLeft (8);
    {
        auto col = strip.removeFromLeft (84);
        modeHead = col.removeFromTop (22);
        monoSwitch.setBounds (col.withSizeKeepingCentre (84, 56).translated (0, -4));
    }
    strip.removeFromLeft (8);
    {
        auto col = strip.removeFromLeft (150);
        doublerHead = col.removeFromTop (22);
        doublerSwitch.setBounds (col.removeFromLeft (64).withSizeKeepingCentre (64, 56).translated (0, -4));
        spreadKnob->setBounds (col.withTrimmedBottom (-8).reduced (4, 0));
    }

    auto right = strip.removeFromRight (6);
    outMeter.setBounds (right.reduced (0, 8));
    strip.removeFromRight (8);
    outputKnob.setBounds (strip.removeFromRight (100));
    strip.removeFromRight (8);
    dividers.push_back (strip.removeFromRight (1).reduced (0, 14));
    strip.removeFromRight (8);
    {
        auto col = strip.removeFromRight (82);
        dynamicsHead = col.removeFromTop (22);
        dynamicsSwitch.setBounds (col.withSizeKeepingCentre (82, 56).translated (0, -4));
    }
    strip.removeFromRight (8);

    // presets: heading, icon row, then  <  menu  >
    {
        auto centre = strip;
        presetsHead = centre.removeFromTop (22);
        auto icons = centre.removeFromTop (30).withSizeKeepingCentre (4 * 34 + 3 * 14, 30);
        for (auto* b : { &savePresetButton, &presetDeleteIcon, &presetImportIcon, &presetSearchIcon })
        {
            b->setBounds (icons.removeFromLeft (34));
            icons.removeFromLeft (14);
        }
        centre.removeFromTop (4);
        auto row = centre.removeFromTop (40);
        prevPreset.setBounds (row.removeFromLeft (30));
        nextPreset.setBounds (row.removeFromRight (30));
        presetBox.setBounds (row.reduced (4, 2));
    }

    // ---- status bar
    statusArea = area.removeFromBottom (40);
    {
        auto sb = statusArea.reduced (18, 6);
        tuner.setBounds (sb.removeFromLeft (290));
        sb.removeFromLeft (16);
        muteButton.setBounds (sb.removeFromLeft (110));
        sb.removeFromLeft (16);
        if (isStandalone)
        {
            bufferBox.setBounds (sb.removeFromLeft (104));
            sb.removeFromLeft (8);
            latencyLabel.setBounds (sb.removeFromLeft (70));
            sb.removeFromLeft (8);
            inputChannelBox.setBounds (sb.removeFromLeft (118));
            sb.removeFromLeft (20);
            streamSwitch.setBounds (sb.removeFromLeft (104));
            sb.removeFromLeft (4);
            streamMoreButton.setBounds (sb.removeFromLeft (34));
            sb.removeFromLeft (16);
            settingsButton.setBounds (sb.removeFromLeft (96));
        }
    }

    // ---- stage
    stageArea = area.reduced (0, 4);
    pedalsPage.setBounds (stageArea.reduced (20, 10));
    for (auto& page : ampPages)
        page->setBounds (stageArea);
    cabPage->setBounds (stageArea);
    eqPage->setBounds (stageArea);
}

//==============================================================================
bool EmberAmpEditor::isInterestedInFileDrag (const juce::StringArray& files)
{
    for (auto& f : files)
        if (EmberAmpProcessor::isIRFile (juce::File (f)))
            return true;
    return false;
}

void EmberAmpEditor::filesDropped (const juce::StringArray& files, int, int)
{
    dragHover = false;
    const int amp = isAmpPage() ? currentPage - 1 : proc.getSelectedAmp();
    for (auto& f : files)
        if (proc.loadIR (amp, juce::File (f)))
            break;
    ampPages[amp]->refresh();
    repaint();
}

//==============================================================================
float EmberAmpEditor::detectPitch()
{
    // YIN pitch detection on the most recent input samples
    const double sr = proc.getSampleRateForTuner();
    const int total = (int) pitchBuffer.size();
    proc.copyRecentInput (pitchBuffer.data(), total);

    const int maxTau = juce::jmin ((int) (sr / 60.0), total / 2);
    const int minTau = juce::jmax (2, (int) (sr / 1200.0));
    const int window = total - maxTau;
    const float* x = pitchBuffer.data();

    double energy = 0.0;
    for (int j = 0; j < window; ++j) energy += (double) x[j] * x[j];
    if (std::sqrt (energy / window) < 0.002) return -1.0f;

    yin.assign ((size_t) maxTau + 2, 1.0f);
    double running = 0.0;
    for (int tau = 1; tau <= maxTau; ++tau)
    {
        double sum = 0.0;
        for (int j = 0; j < window; ++j)
        {
            const double d = x[j] - x[j + tau];
            sum += d * d;
        }
        running += sum;
        yin[(size_t) tau] = running > 0.0 ? (float) (sum * tau / running) : 1.0f;
    }

    int tau = -1;
    for (int t = minTau; t < maxTau; ++t)
        if (yin[(size_t) t] < 0.12f)
        {
            while (t + 1 < maxTau && yin[(size_t) t + 1] < yin[(size_t) t]) ++t;
            tau = t;
            break;
        }
    if (tau < 1) return -1.0f;

    const float s0 = yin[(size_t) tau - 1], s1 = yin[(size_t) tau], s2 = yin[(size_t) tau + 1];
    const float denom = s0 - 2.0f * s1 + s2;
    const float refined = std::abs (denom) > 1e-9f ? (float) tau + 0.5f * (s0 - s2) / denom : (float) tau;
    return (float) (sr / refined);
}

void EmberAmpEditor::updateMuteButton()
{
    const bool muted = muteButton.getToggleState();
    if (muted == lastMuteShown && muteButton.getButtonText().isNotEmpty())
        return;
    lastMuteShown = muted;
    muteButton.setButtonText (muted ? "INPUT MUTED" : "INPUT ON");
}

bool EmberAmpEditor::keyPressed (const juce::KeyPress& key)
{
    const auto c = key.getTextCharacter();
    if (c == 'm' || c == 'M') { muteButton.triggerClick(); return true; }
    if (c >= '1' && c <= '7')  { showPage (c - '1'); return true; }   // 1 = pedals, 2..5 = amps, 6 = cab, 7 = eq
    return false;
}

//==============================================================================
// Preset menu: factory presets grouped by amp (ids 1..16), your presets (ids 1000..), delete (id 9000)
static constexpr int userPresetIdBase = 1000, deletePresetId = 9000;

void EmberAmpEditor::rebuildPresetMenu()
{
    presetBox.clear (juce::dontSendNotification);
    for (int a = 0; a < EmberAmpProcessor::numAmps; ++a)
    {
        presetBox.addSectionHeading (EmberAmpProcessor::ampName (a) + " amp");
        for (int i = 0; i < EmberAmpProcessor::presetsPerAmp; ++i)
        {
            const int index = a * EmberAmpProcessor::presetsPerAmp + i;
            presetBox.addItem (proc.getProgramName (index), index + 1);
        }
    }

    userPresetFiles = proc.getUserPresets();
    presetBox.addSectionHeading ("My presets");
    if (userPresetFiles.isEmpty())
    {
        presetBox.addItem ("(click SAVE AS... to add one)", deletePresetId - 1);
        presetBox.setItemEnabled (deletePresetId - 1, false);
    }
    for (int k = 0; k < userPresetFiles.size(); ++k)
        presetBox.addItem (userPresetFiles[k].getFileNameWithoutExtension(), userPresetIdBase + k);

    if (proc.getCurrentUserPreset().isNotEmpty())
    {
        presetBox.addSeparator();
        presetBox.addItem ("Delete \"" + proc.getCurrentUserPreset() + "\"...", deletePresetId);
    }
    if (const int id = currentPresetMenuId(); id != 0)
        presetBox.setSelectedId (id, juce::dontSendNotification);
    else
        presetBox.setText (EmberAmpProcessor::ampName (proc.getSelectedAmp()) + " amp - pick a preset", juce::dontSendNotification);
    lastProgramShown = proc.getCurrentProgram();
    lastUserPresetShown = proc.getCurrentUserPreset();
}

int EmberAmpEditor::currentPresetMenuId() const
{
    const auto user = proc.getCurrentUserPreset();
    if (user.isNotEmpty())
    {
        for (int k = 0; k < userPresetFiles.size(); ++k)
            if (userPresetFiles[k].getFileNameWithoutExtension() == user)
                return userPresetIdBase + k;
        return 0;
    }
    if (EmberAmpProcessor::programAmp (proc.getCurrentProgram()) != proc.getSelectedAmp())
        return 0;   // you switched to another amp since loading this preset
    return proc.getCurrentProgram() + 1;
}

void EmberAmpEditor::stepPreset (int delta)
{
    // the ← → arrows walk through every preset in menu order (factory, then yours)
    std::vector<int> ids;
    for (int i = 0; i < proc.getNumPrograms(); ++i) ids.push_back (i + 1);
    for (int k = 0; k < userPresetFiles.size(); ++k) ids.push_back (userPresetIdBase + k);

    const int current = currentPresetMenuId();
    int pos = -1;
    for (size_t i = 0; i < ids.size(); ++i) if (ids[i] == current) pos = (int) i;
    if (pos < 0) pos = delta > 0 ? -1 : (int) ids.size();
    pos = (pos + delta + (int) ids.size()) % (int) ids.size();
    presetBox.setSelectedId (ids[(size_t) pos], juce::sendNotificationSync);
}

void EmberAmpEditor::deleteCurrentPreset()
{
    if (proc.getCurrentUserPreset().isEmpty()) return;
    presetBox.setSelectedId (deletePresetId, juce::sendNotificationSync);   // same confirm-and-delete path as the menu
}

void EmberAmpEditor::importPreset()
{
    importChooser = std::make_unique<juce::FileChooser> ("Import an Ember Amp preset", juce::File::getSpecialLocation (juce::File::userHomeDirectory), "*.emberpreset");
    juce::Component::SafePointer<EmberAmpEditor> safe (this);
    importChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                [safe] (const juce::FileChooser& fc)
                                {
                                    if (safe == nullptr || ! fc.getResult().existsAsFile()) return;
                                    auto dest = EmberAmpProcessor::getUserPresetFolder().getChildFile (fc.getResult().getFileName()).getNonexistentSibling (false);
                                    EmberAmpProcessor::getUserPresetFolder().createDirectory();
                                    if (fc.getResult().copyFileTo (dest) && safe->proc.loadUserPreset (dest))
                                        safe->presetsChanged();
                                });
}

void EmberAmpEditor::presetChosen()
{
    const int id = presetBox.getSelectedId();
    if (id == deletePresetId)
    {
        presetBox.setSelectedId (currentPresetMenuId(), juce::dontSendNotification);
        const auto name = proc.getCurrentUserPreset();
        juce::Component::SafePointer<EmberAmpEditor> safe (this);
        juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                        .withIconType (juce::MessageBoxIconType::WarningIcon)
                                        .withTitle ("Delete preset")
                                        .withMessage ("Delete \"" + name + "\"? This can't be undone.")
                                        .withButton ("Delete").withButton ("Cancel")
                                        .withAssociatedComponent (this),
                                      [safe, name] (int result)
                                      {
                                          if (safe == nullptr || result != 1) return;
                                          EmberAmpProcessor::getUserPresetFolder().getChildFile (name + ".emberpreset").deleteFile();
                                          safe->proc.clearCurrentUserPreset();
                                          safe->presetsChanged();
                                      });
        return;
    }

    if (id >= userPresetIdBase && id - userPresetIdBase < userPresetFiles.size())
        proc.loadUserPreset (userPresetFiles[id - userPresetIdBase]);
    else if (id >= 1 && id <= proc.getNumPrograms())
        proc.setCurrentProgram (id - 1);

    presetsChanged();
}

void EmberAmpEditor::askToSavePreset()
{
    auto* w = new juce::AlertWindow ("Save preset", "Name your preset:", juce::MessageBoxIconType::NoIcon, this);
    const auto suggestion = proc.getCurrentUserPreset().isNotEmpty() ? proc.getCurrentUserPreset()
                                                                      : "My " + proc.getProgramName (proc.getCurrentProgram());
    w->addTextEditor ("name", suggestion);
    w->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
    w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));

    juce::Component::SafePointer<EmberAmpEditor> safe (this);
    w->enterModalState (true, juce::ModalCallbackFunction::create ([safe, w] (int result)
    {
        if (safe == nullptr || result != 1) return;
        const auto name = juce::File::createLegalFileName (w->getTextEditorContents ("name").trim());
        if (name.isEmpty()) return;

        auto doSave = [safe, name]
        {
            if (safe == nullptr) return;
            if (! safe->proc.saveUserPreset (name))
                juce::AlertWindow::showAsync (juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::WarningIcon)
                                                .withTitle ("Couldn't save preset").withMessage ("Couldn't write the preset file.")
                                                .withButton ("OK"), nullptr);
            safe->presetsChanged();
        };

        if (EmberAmpProcessor::getUserPresetFolder().getChildFile (name + ".emberpreset").existsAsFile())
            juce::AlertWindow::showAsync (juce::MessageBoxOptions().withIconType (juce::MessageBoxIconType::QuestionIcon)
                                            .withTitle ("Replace preset?")
                                            .withMessage ("A preset named \"" + name + "\" already exists. Replace it?")
                                            .withButton ("Replace").withButton ("Cancel"),
                                          [doSave] (int r) { if (r == 1) doSave(); });
        else
            doSave();
    }), true);
}

//==============================================================================
void EmberAmpEditor::refreshLatencyUI()
{
   #if JucePlugin_Build_Standalone
    if (! isStandalone) return;

    auto* dm = getStandaloneDeviceManager();
    auto* dev = dm != nullptr ? dm->getCurrentAudioDevice() : nullptr;
    if (dev == nullptr)
    {
        latencyLabel.setText ("no device", juce::dontSendNotification);
        latencyLabel.setColour (juce::Label::textColourId, Palette::muted);
        return;
    }

    const int bs = dev->getCurrentBufferSizeSamples();
    const double sr = dev->getCurrentSampleRate();

    const auto active = dev->getActiveInputChannels();
    const auto inNames = dev->getInputChannelNames();
    const auto key = dev->getName() + "|" + juce::String (sr) + "|" + juce::String (bs) + "|" + active.toString (2) + "|" + juce::String (inNames.size());
    if (key != lastDeviceKey)
    {
        lastDeviceKey = key;

        inputChannelBox.clear (juce::dontSendNotification);
        for (int c = 0; c < 6; ++c)
        {
            const bool exists = c < inNames.size();
            inputChannelBox.addItem ("Input " + juce::String (c + 1) + (exists ? juce::String() : juce::String (" (n/a)")), c + 1);
            inputChannelBox.setItemEnabled (c + 1, exists);
        }
        const int first = active.findNextSetBit (0);
        if (first >= 0 && first < 6) inputChannelBox.setSelectedId (first + 1, juce::dontSendNotification);
        else                          inputChannelBox.setText ("Input -", juce::dontSendNotification);

        // a short list (the usual powers of two the device offers, plus whatever is in use now);
        // any other size can be typed into the box
        bufferBox.clear (juce::dontSendNotification);
        const auto avail = dev->getAvailableBufferSizes();
        juce::Array<int> shown;
        for (int s : { 16, 32, 64, 128, 256, 512, 1024, 2048 })
            if (avail.contains (s)) shown.add (s);
        if (! shown.contains (bs)) shown.add (bs);
        if (shown.isEmpty()) for (int s : avail) if (s >= 16 && s <= 2048) shown.add (s);
        shown.sort();
        for (int s : shown)
            bufferBox.addItem (juce::String (s) + " smp", s);
        bufferBox.setSelectedId (bs, juce::dontSendNotification);
    }

    const int total = dev->getInputLatencyInSamples() + dev->getOutputLatencyInSamples() + 2 * bs + proc.getLatencySamples();
    const double ms = sr > 0 ? 1000.0 * total / sr : 0.0;
    latencyLabel.setText (juce::String (ms, 1) + " ms", juce::dontSendNotification);
    latencyLabel.setColour (juce::Label::textColourId, ms <= 10.0 ? Palette::good : ms <= 20.0 ? Palette::hot : juce::Colour (0xffff6a5c));
   #endif
}

void EmberAmpEditor::timerCallback()
{
    updateMuteButton();
    if (frameCounter % 15 == 0)
        refreshLatencyUI();
    if (isStandalone && frameCounter % 300 == 150)   // every ~10 s
    {
       #if JucePlugin_Build_Standalone
        // store your average playing level so the amps can be volume-matched at it
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* settings = holder->settings.get())
                if (const int cnt = proc.playPeakCount.load(); cnt > 0)
                {
                    settings->setValue ("emberPlayPeakDb", proc.playPeakDbSum.load() / cnt);
                    settings->setValue ("emberPlaySeconds", cnt * 0.1);
                }
       #endif
        saveStandaloneState (false);
    }

   #if JucePlugin_Build_Standalone
    if (isStandalone && frameCounter % 60 == 30)     // every ~2 s: switch back to your interface if it returned
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* settings = holder->settings.get())
                PreferredAudio::restore (holder->deviceManager, *settings);
   #endif

    inMeter.push (proc.inputPeak.exchange (0.0f));
    outMeter.push (proc.outputPeak.exchange (0.0f));

    // which amp is live (dot on its tab); follow it if a preset/host switched amps
    const int sel = proc.getSelectedAmp();
    if (sel != lastSelectedAmp)
    {
        lastSelectedAmp = sel;
        for (int a = 0; a < EmberAmpProcessor::numAmps; ++a)
        {
            tabs[a + 1].getProperties().set ("live", a == sel);
            tabs[a + 1].repaint();
        }
        if (isAmpPage() && currentPage - 1 != sel)
            showPage (1 + sel);
        rebuildPresetMenu();
    }

    if (proc.getCurrentProgram() != lastProgramShown || proc.getCurrentUserPreset() != lastUserPresetShown)
        presetsChanged();
    presetDeleteIcon.setEnabled (proc.getCurrentUserPreset().isNotEmpty());

    if (frameCounter % 6 == 0)
    {
        for (auto& page : ampPages) page->refresh();
        pedalsPage.refresh();
        if (currentPage == cabPageIndex) cabPage->refresh();
        if (currentPage == eqPageIndex) eqPage->refresh();
    }

   #if JucePlugin_Build_Standalone
    // Stream: keep it matched to your interface's sample rate, and retry if its device went away
    if (stream != nullptr && streamWanted && frameCounter % 90 == 45)
        if (auto* dm = getStandaloneDeviceManager())
            if (auto* dev = dm->getCurrentAudioDevice())
                if (! stream->isRunning() || std::abs (stream->getSampleRate() - dev->getCurrentSampleRate()) > 1.0)
                    startStream (false);
   #endif

    if (++frameCounter % 2 == 0)
        tuner.setFrequency (detectPitch());
}

//==============================================================================
// Stream to Discord
#if JucePlugin_Build_Standalone
class StreamPanel : public juce::Component, private juce::Timer
{
public:
    explicit StreamPanel (EmberAmpEditor& e) : ed (e)
    {
        auto* settings = juce::StandalonePluginHolder::getInstance()->settings.get();

        title.setText ("STREAM TO DISCORD", juce::dontSendNotification);
        title.setFont (spaced (14.0f, true, 0.2f));
        addAndMakeVisible (title);
        info.setText ("Sends Ember Amp (and your mic) to a virtual cable. In Discord, pick that cable as your "
                      "microphone and turn off Noise Suppression, Echo Cancellation and Automatic Gain Control.",
                      juce::dontSendNotification);
        info.setFont (juce::FontOptions (13.0f));
        info.setColour (juce::Label::textColourId, Palette::text.withAlpha (0.75f));
        info.setJustificationType (juce::Justification::topLeft);
        addAndMakeVisible (info);

        for (auto* l : { &sendLabel, &micLabel, &guitarLabel, &micLevelLabel })
        {
            l->setFont (spaced (11.5f, true, 0.15f));
            l->setColour (juce::Label::textColourId, Palette::muted);
            addAndMakeVisible (l);
        }
        sendLabel.setText ("SEND TO", juce::dontSendNotification);
        micLabel.setText ("MIC", juce::dontSendNotification);
        guitarLabel.setText ("AMP LEVEL", juce::dontSendNotification);
        micLevelLabel.setText ("MIC LEVEL", juce::dontSendNotification);

        // outputs: the virtual cable first
        const auto cable = StreamOutput::findVirtualCable();
        const auto saved = settings != nullptr ? settings->getValue ("emberStreamDevice") : juce::String();
        outputs = StreamOutput::listDevices (false);
        for (int i = 0; i < outputs.size(); ++i)
            sendBox.addItem (outputs[i] + (outputs[i] == cable ? "  (virtual cable)" : ""), i + 1);
        const int pick = outputs.indexOf (saved.isNotEmpty() ? saved : cable);
        if (pick >= 0) sendBox.setSelectedId (pick + 1, juce::dontSendNotification);
        else           sendBox.setText ("Install a virtual cable first", juce::dontSendNotification);
        sendBox.onChange = [this] { apply(); };
        addAndMakeVisible (sendBox);

        // mic: any microphone on the computer (built-in, headset, USB) or another input on your interface
        micBox.addItem ("Off - guitar only", 1);
        auto& mainDm = juce::StandalonePluginHolder::getInstance()->deviceManager;
        const auto mainIn = mainDm.getAudioDeviceSetup().inputDeviceName;
        int mainIns = 0;
        if (auto* dev = mainDm.getCurrentAudioDevice())
            mainIns = dev->getInputChannelNames().size();
        for (auto& m : StreamOutput::listMics())
        {
            const bool isMain = m.device == mainIn;
            const int n = isMain ? mainIns : m.numChannels;
            for (int ch = 0; ch < juce::jmin (n, 8); ++ch)
            {
                juce::String label = m.device;
                if (n > 1) label << " - input " << (ch + 1);
                if (isMain) label << "  (your interface)";
                mics.push_back ({ m.device, ch });
                micBox.addItem (label, (int) mics.size() + 1);
            }
        }
        const int micCh = settings != nullptr ? settings->getIntValue ("emberStreamMicCh", -1) : -1;
        auto micDev = settings != nullptr ? settings->getValue ("emberStreamMicDevice") : juce::String();
        if (micDev.isEmpty()) micDev = mainIn;   // older setting: an input on the interface
        int sel = 1;
        for (size_t i = 0; i < mics.size(); ++i)
            if (micCh >= 0 && mics[i].device == micDev && mics[i].channel == micCh)
                sel = (int) i + 2;
        micBox.setSelectedId (sel, juce::dontSendNotification);
        micBox.onChange = [this] { apply(); };
        addAndMakeVisible (micBox);

        for (auto* s : { &guitarLevel, &micLevel })
        {
            s->setSliderStyle (juce::Slider::LinearHorizontal);
            s->setTextBoxStyle (juce::Slider::TextBoxRight, false, 64, 20);
            s->setColour (juce::Slider::trackColourId, juce::Colour (0xff7f8cff));
            s->setColour (juce::Slider::backgroundColourId, juce::Colours::white.withAlpha (0.1f));
            s->setColour (juce::Slider::thumbColourId, juce::Colours::white);
            s->setTextValueSuffix (" dB");
            s->setNumDecimalPlacesToDisplay (1);
            addAndMakeVisible (s);
        }
        guitarLevel.setRange (-24.0, 12.0, 0.5);
        micLevel.setRange (-24.0, 24.0, 0.5);
        guitarLevel.setValue (juce::Decibels::gainToDecibels (ed.stream->guitarGain.load()), juce::dontSendNotification);
        micLevel.setValue (juce::Decibels::gainToDecibels (ed.stream->micGain.load()), juce::dontSendNotification);
        guitarLevel.setDoubleClickReturnValue (true, 0.0);
        micLevel.setDoubleClickReturnValue (true, 0.0);
        guitarLevel.onValueChange = [this] { ed.stream->guitarGain = juce::Decibels::decibelsToGain ((float) guitarLevel.getValue()); ed.saveStreamSettings(); };
        micLevel.onValueChange    = [this] { ed.stream->micGain    = juce::Decibels::decibelsToGain ((float) micLevel.getValue());    ed.saveStreamSettings(); };

        status.setFont (juce::FontOptions (13.0f, juce::Font::bold));
        status.setJustificationType (juce::Justification::topLeft);
        addAndMakeVisible (status);
        getCable.setButtonText ("Get the free virtual cable");
       #if JUCE_MAC
        getCable.setURL (juce::URL ("https://existential.audio/blackhole/"));
       #else
        getCable.setURL (juce::URL ("https://vb-audio.com/Cable/"));
       #endif
        getCable.setFont (juce::FontOptions (13.0f), false, juce::Justification::centredLeft);
        getCable.setColour (juce::HyperlinkButton::textColourId, juce::Colour (0xff9aa4ff));
        addAndMakeVisible (getCable);

        setSize (420, 330);
        timerCallback();
        startTimerHz (10);
    }

    void paint (juce::Graphics& g) override
    {
        // little level meters next to the status
        auto m = meterArea.toFloat();
        for (int k = 0; k < 2; ++k)
        {
            auto bar = m.removeFromTop (5.0f);
            m.removeFromTop (4.0f);
            g.setColour (juce::Colours::white.withAlpha (0.08f));
            g.fillRoundedRectangle (bar, 2.0f);
            const float db = juce::Decibels::gainToDecibels (k == 0 ? outLevel : micLevelShown, -60.0f);
            g.setColour (k == 0 ? juce::Colour (0xff7f8cff) : Palette::good);
            g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * juce::jlimit (0.0f, 1.0f, (db + 60.0f) / 60.0f)), 2.0f);
        }
        g.setColour (Palette::muted);
        g.setFont (spaced (10.0f, true, 0.15f));
        g.drawText ("TO DISCORD", meterArea.translated (0, -14).withHeight (12), juce::Justification::left);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (18, 16);
        title.setBounds (r.removeFromTop (22));
        r.removeFromTop (4);
        info.setBounds (r.removeFromTop (52));
        r.removeFromTop (8);
        auto row = [&r] (juce::Label& l, juce::Component& c)
        {
            auto line = r.removeFromTop (30);
            l.setBounds (line.removeFromLeft (90));
            c.setBounds (line);
            r.removeFromTop (8);
        };
        row (sendLabel, sendBox);
        row (micLabel, micBox);
        row (guitarLabel, guitarLevel);
        row (micLevelLabel, micLevel);
        r.removeFromTop (4);
        auto bottom = r.removeFromTop (40);
        meterArea = bottom.removeFromRight (120).withTrimmedTop (16).withHeight (14);
        status.setBounds (bottom.withTrimmedRight (10));
        getCable.setBounds (r.removeFromTop (22));
    }

private:
    void apply()
    {
        if (auto* settings = juce::StandalonePluginHolder::getInstance()->settings.get())
        {
            const int idx = sendBox.getSelectedId() - 1;
            if (juce::isPositiveAndBelow (idx, outputs.size()))
                settings->setValue ("emberStreamDevice", outputs[idx]);
            const int m = micBox.getSelectedId() - 2;
            const bool on = juce::isPositiveAndBelow (m, (int) mics.size());
            settings->setValue ("emberStreamMicDevice", on ? mics[(size_t) m].device : juce::String());
            settings->setValue ("emberStreamMicCh", on ? mics[(size_t) m].channel : -1);
        }
        if (ed.streamWanted)
            ed.startStream (false);
    }

    void timerCallback() override
    {
        const auto text = ed.streamStatusText();
        status.setText (text, juce::dontSendNotification);
        status.setColour (juce::Label::textColourId, ed.stream->isRunning() ? Palette::good
                                                                              : ed.streamError.isNotEmpty() ? juce::Colour (0xffff6a5c) : Palette::muted);
        if (++ticks % 20 == 1)   // look for a newly installed cable every 2 s
            getCable.setVisible (StreamOutput::findVirtualCable().isEmpty());
        outLevel = juce::jmax (ed.stream->outPeak.exchange (0.0f), outLevel * 0.8f);
        micLevelShown = juce::jmax (ed.stream->micPeak.exchange (0.0f), micLevelShown * 0.8f);
        repaint (meterArea.expanded (2, 16));
    }

    EmberAmpEditor& ed;
    juce::Label title, info, sendLabel, micLabel, guitarLabel, micLevelLabel, status;
    juce::ComboBox sendBox, micBox;
    juce::Slider guitarLevel, micLevel;
    juce::HyperlinkButton getCable;
    juce::StringArray outputs;
    struct MicChoice { juce::String device; int channel; };
    std::vector<MicChoice> mics;
    juce::Rectangle<int> meterArea;
    float outLevel = 0.0f, micLevelShown = 0.0f;
    int ticks = 0;
};
#endif

juce::String EmberAmpEditor::streamStatusText() const
{
   #if JucePlugin_Build_Standalone
    if (stream == nullptr) return {};
    if (stream->isRunning())
    {
        if (stream->getMicProblem().isNotEmpty())
            return "Live: amp only. " + stream->getMicProblem();
        return "Live: sending to " + stream->getOutputName() + (stream->hasMic() ? " (amp + mic)" : " (amp)");
    }
    if (streamError.isNotEmpty()) return streamError;
    if (StreamOutput::findVirtualCable().isEmpty())
       #if JUCE_MAC
        return "No virtual cable yet. Install BlackHole 2ch (free), then reopen this panel.";
       #else
        return "No virtual cable yet. Install VB-Audio Virtual Cable (free), then reopen this panel.";
       #endif
    return "Off. Turn on STREAM to start.";
   #else
    return {};
   #endif
}

void EmberAmpEditor::startStream (bool showProblems)
{
   #if JucePlugin_Build_Standalone
    auto* holder = juce::StandalonePluginHolder::getInstance();
    if (stream == nullptr || holder == nullptr) return;
    auto* settings = holder->settings.get();

    StreamOutput::Settings s;
    s.outputDevice = settings != nullptr ? settings->getValue ("emberStreamDevice") : juce::String();
    const auto outputs = StreamOutput::listDevices (false);
    if (s.outputDevice.isEmpty() || ! outputs.contains (s.outputDevice))
        s.outputDevice = StreamOutput::findVirtualCable();

    const auto mainSetup = holder->deviceManager.getAudioDeviceSetup();
    if (auto* dev = holder->deviceManager.getCurrentAudioDevice())
    {
        s.sampleRate = dev->getCurrentSampleRate();
        s.bufferSize = dev->getCurrentBufferSizeSamples();   // never override the buffer you picked
    }
    s.micChannel = settings != nullptr ? settings->getIntValue ("emberStreamMicCh", -1) : -1;
    s.micDevice = settings != nullptr ? settings->getValue ("emberStreamMicDevice") : juce::String();
    if (s.micDevice.isEmpty()) s.micDevice = mainSetup.inputDeviceName;   // older setting: an input on the interface
    if (s.micChannel < 0) s.micDevice.clear();

    if (s.outputDevice.isEmpty())
    {
        stream->stop();
        streamError = StreamOutput::listDevices (false).isEmpty() ? "No audio outputs found." : juce::String();
    }
    else if (s.outputDevice == mainSetup.outputDeviceName)
    {
        stream->stop();   // never send a second copy into your own speakers / headphones
        streamError = "Pick a virtual cable, not the device you listen on.";
    }
    else
        streamError = stream->start (s);

    if (! stream->isRunning() && showProblems)
        showStreamPanel();
   #else
    juce::ignoreUnused (showProblems);
   #endif
}

void EmberAmpEditor::stopStream()
{
    if (stream != nullptr) stream->stop();
    streamError.clear();
}

void EmberAmpEditor::saveStreamSettings()
{
   #if JucePlugin_Build_Standalone
    if (auto* holder = juce::StandalonePluginHolder::getInstance())
        if (auto* settings = holder->settings.get(); settings != nullptr && stream != nullptr)
        {
            settings->setValue ("emberStreamOn", streamWanted);
            settings->setValue ("emberStreamGuitarDb", juce::Decibels::gainToDecibels (stream->guitarGain.load()));
            settings->setValue ("emberStreamMicDb", juce::Decibels::gainToDecibels (stream->micGain.load()));
        }
   #endif
}

void EmberAmpEditor::showStreamPanel()
{
   #if JucePlugin_Build_Standalone
    if (stream == nullptr) return;
    juce::CallOutBox::launchAsynchronously (std::make_unique<StreamPanel> (*this), streamMoreButton.getBounds(), this);
   #endif
}
