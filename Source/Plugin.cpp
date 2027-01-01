#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

constexpr int N = 14;
struct Knob { const char* name; float lo, hi, def; };
struct Module { const char* name; Knob k[3]; };
static const Module mods[N] = {
  {"Clean",  {{"Low cut Hz",20,300,90},   {"Mud dB",-12,0,-3},    {"Mud Hz",150,600,300}}},
  {"De-ess", {{"Thresh dB",-50,0,-28},    {"Split Hz",3000,10000,6000}, {"Max cut dB",0,18,8}}},
  {"Comp",   {{"Thresh dB",-50,0,-22},    {"Ratio",1,20,4},       {"Makeup dB",0,18,5}}},
  {"Tone",   {{"Presence dB",-12,12,2},   {"Air dB",-12,12,3},    {"Body dB",-12,12,0}}},
  {"Drive",  {{"Drive dB",0,30,8},        {"Mix",0,1,0.35f},      {"Trim dB",-12,6,-1}}},
  {"Delay",  {{"Time ms",40,800,320},     {"Feedback",0,0.85f,0.25f}, {"Mix",0,1,0.12f}}},
  {"Reverb", {{"Size",0,1,0.5f},          {"Damping",0,1,0.5f},   {"Mix",0,1,0.15f}}},
  {"Clip",   {{"Gain dB",-12,18,0},       {"Ceiling dB",-12,0,-1},{"Mix",0,1,1}}},
  {"Chorus", {{"Rate Hz",0.1f,5,0.6f},  {"Depth ms",0,6,2},     {"Mix",0,1,0.25f}}},
  {"Gate",    {{"Thresh dB",-80,-20,-55}, {"Cut dB",0,40,15},     {"Release ms",30,500,150}}},
  {"Limiter", {{"Drive dB",0,18,0},       {"Ceiling dB",-12,0,-1},{"Release ms",10,500,80}}},
  {"Fast comp",{{"Thresh dB",-50,0,-18},  {"Ratio",2,20,8},       {"Makeup dB",0,18,3}}},
  {"Flanger", {{"Rate Hz",0.05f,3,0.25f}, {"Depth ms",0,4,1.5f},  {"Mix",0,1,0.35f}}},
  {"Doubler", {{"Spread ms",8,40,18},     {"Drift ms",0,3,1},     {"Mix",0,1,0.3f}}}
};
static String pid(int m, int k) { return "m" + String(m) + "k" + String(k); }
static String onId(int m) { return "m" + String(m) + "on"; }
constexpr uint64 defaultOrder = 0xA765D8C432B109ULL; // 4 bits per slot

static bool validOrder(uint64 o) {
  int seen = 0;
  for (int i = 0; i < N; ++i) { int m = (o >> (4*i)) & 15; if (m >= N) return false; seen |= 1 << m; }
  return seen == (1 << N) - 1 && (o >> (4*N)) == 0;
}

static AudioProcessorValueTreeState::ParameterLayout layout() {
  AudioProcessorValueTreeState::ParameterLayout l;
  for (int m = 0; m < N; ++m) {
    l.add(std::make_unique<AudioParameterBool>(ParameterID{onId(m),1}, String(mods[m].name) + " on", m < 8));
    for (int k = 0; k < 3; ++k) { auto& d = mods[m].k[k];
      l.add(std::make_unique<AudioParameterFloat>(ParameterID{pid(m,k),1},
            String(mods[m].name) + " " + d.name, NormalisableRange<float>(d.lo,d.hi,0.01f), d.def)); }
  }
  l.add(std::make_unique<AudioParameterBool>(ParameterID{"pingpong",1}, "Delay ping-pong", false));
  return l;
}

class VoxLane : public AudioProcessor {
public:
  AudioProcessorValueTreeState state { *this, nullptr, "VoxLane", layout() };
  std::atomic<uint64> order { defaultOrder };

  VoxLane() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo())
                                              .withOutput("Out", AudioChannelSet::stereo())) {
    ping = state.getRawParameterValue("pingpong");
    for (int m = 0; m < N; ++m) { on[m] = state.getRawParameterValue(onId(m));
      for (int k = 0; k < 3; ++k) p[m][k] = state.getRawParameterValue(pid(m,k)); }
  }
  bool isBusesLayoutSupported(const BusesLayout& b) const override {
    auto o = b.getMainOutputChannelSet();
    return o == b.getMainInputChannelSet() && (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo());
  }
  void prepareToPlay(double rate, int block) override {
    sr = rate;
    dsp::ProcessSpec s { rate, (uint32) jmax(1, block), (uint32) getTotalNumOutputChannels() };
    updateFilters();
    for (auto* f : { &cut, &mud, &presence, &air, &body }) { f->prepare(s); f->reset(); }
    split.prepare(s); split.reset();
    comp.prepare(s); comp.reset(); comp.setAttack(5.0f); comp.setRelease(90.0f);
    delay.setMaximumDelayInSamples((int) rate + 4); delay.prepare(s); delay.reset();
    verb.prepare(s); verb.reset();
    wobble.setMaximumDelayInSamples((int) (rate * 0.05) + 4); wobble.prepare(s); wobble.reset(); phase = 0;
    for (auto* d : { &flange, &twin }) { d->setMaximumDelayInSamples((int) (rate * 0.06) + 4); d->prepare(s); d->reset(); }
    fast.prepare(s); fast.reset(); fast.setAttack(0.5f); fast.setRelease(50.0f);
    gateEnv = 0; gateGain = limitGain = 1; flangePhase = twinPhase = 0;
    time.reset(rate, 0.15); time.setCurrentAndTargetValue(v(5,0) * 0.001f * (float) rate);
    env[0] = env[1] = 0;
  }
  void releaseResources() override {}

  void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override {
    ScopedNoDenormals nd;
    updateFilters();
    dsp::AudioBlock<float> block(buf);
    dsp::ProcessContextReplacing<float> ctx(block);
    const auto o = order.load();
    for (int i = 0; i < N; ++i) {
      const int m = (int) ((o >> (4*i)) & 15);
      if (on[m]->load() < 0.5f) continue;
      switch (m) {
        case 0: cut.process(ctx); mud.process(ctx); break;
        case 1: deEss(buf); break;
        case 2: comp.setThreshold(v(2,0)); comp.setRatio(v(2,1)); comp.process(ctx);
                buf.applyGain(Decibels::decibelsToGain(v(2,2))); break;
        case 3: presence.process(ctx); air.process(ctx); body.process(ctx); break;
        case 4: drive(buf); break;
        case 5: echo(buf); break;
        case 6: { Reverb::Parameters r; r.roomSize = v(6,0); r.damping = v(6,1);
                  r.wetLevel = v(6,2) * 0.5f; r.dryLevel = 0.5f * (1.0f - 0.5f * v(6,2));
                  verb.setParameters(r); verb.process(ctx); } break;
        case 7: clip(buf); break;
        case 8: chorus(buf); break;
        case 9: gate(buf); break;
        case 10: limit(buf); break;
        case 11: fast.setThreshold(v(11,0)); fast.setRatio(v(11,1)); fast.process(ctx);
                 buf.applyGain(Decibels::decibelsToGain(v(11,2))); break;
        case 12: flanger(buf); break;
        default: doubler(buf); break;
      }
    }
  }

  const String getName() const override { return "VoxLane"; }
  bool acceptsMidi() const override { return false; }
  bool producesMidi() const override { return false; }
  double getTailLengthSeconds() const override { return 5.0; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const String getProgramName(int) override { return {}; }
  void changeProgramName(int, const String&) override {}
  bool hasEditor() const override { return true; }
  AudioProcessorEditor* createEditor() override;

  void getStateInformation(MemoryBlock& out) override {
    auto t = state.copyState(); t.setProperty("order", (int64) order.load(), nullptr);
    if (auto xml = t.createXml()) copyXmlToBinary(*xml, out);
  }
  void setStateInformation(const void* data, int size) override {
    if (auto xml = getXmlFromBinary(data, size)) if (xml->hasTagName("VoxLane")) {
      auto t = ValueTree::fromXml(*xml);
      auto o = (uint64) (int64) t.getProperty("order", (int64) defaultOrder);
      order = validOrder(o) ? o : defaultOrder;
      state.replaceState(t);
    }
  }

private:
  using Filter = dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>>;
  Filter cut, mud, presence, air, body;
  dsp::LinkwitzRileyFilter<float> split;
  dsp::Compressor<float> comp;
  dsp::DelayLine<float, dsp::DelayLineInterpolationTypes::Linear> delay;
  dsp::Reverb verb;
  SmoothedValue<float> time;
  dsp::DelayLine<float, dsp::DelayLineInterpolationTypes::Linear> wobble, flange, twin;
  dsp::Compressor<float> fast;
  float gateEnv = 0, gateGain = 1, limitGain = 1; double flangePhase = 0, twinPhase = 0;
  std::atomic<float>* ping = nullptr; double phase = 0;
  std::atomic<float>* on[N] {}; std::atomic<float>* p[N][3] {};
  double sr = 44100; float env[2] {};

  float v(int m, int k) const { return p[m][k]->load(); }
  float hz(float f) const { return jmin(f, (float) sr * 0.45f); }
  void updateFilters() {
    using C = dsp::IIR::ArrayCoefficients<float>;
    auto g = [](float db) { return Decibels::decibelsToGain(db); };
    *cut.state      = C::makeHighPass(sr, v(0,0));
    *mud.state      = C::makePeakFilter(sr, v(0,2), 1.0f, g(v(0,1)));
    *presence.state = C::makePeakFilter(sr, hz(3500), 0.8f, g(v(3,0)));
    *air.state      = C::makeHighShelf(sr, hz(11000), 0.7f, g(v(3,1)));
    *body.state     = C::makeLowShelf(sr, 200, 0.7f, g(v(3,2)));
    split.setCutoffFrequency(hz(v(1,1)));
  }
  void deEss(AudioBuffer<float>& b) {
    const float att = std::exp(-1.0f / (0.001f * (float) sr)), rel = std::exp(-1.0f / (0.06f * (float) sr));
    for (int c = 0; c < b.getNumChannels(); ++c) { auto* d = b.getWritePointer(c);
      for (int i = 0; i < b.getNumSamples(); ++i) {
        float lo, hi; split.processSample(c, d[i], lo, hi);
        const float a = std::abs(hi), co = a > env[c] ? att : rel;
        env[c] = a + co * (env[c] - a);
        const float over = Decibels::gainToDecibels(env[c]) - v(1,0);
        d[i] = lo + hi * Decibels::decibelsToGain(-jlimit(0.0f, v(1,2), over));
      } }
  }
  void drive(AudioBuffer<float>& b) {
    const float g = Decibels::decibelsToGain(v(4,0)), mix = v(4,1), trim = Decibels::decibelsToGain(v(4,2));
    for (int c = 0; c < b.getNumChannels(); ++c) { auto* d = b.getWritePointer(c);
      for (int i = 0; i < b.getNumSamples(); ++i)
        d[i] = (d[i] * (1 - mix) + mix * std::tanh(d[i] * g) / std::tanh(g)) * trim; }
  }
  void echo(AudioBuffer<float>& b) {
    time.setTargetValue(v(5,0) * 0.001f * (float) sr);
    const float fb = v(5,1), mix = v(5,2);
    const bool cross = ping->load() > 0.5f && b.getNumChannels() == 2;
    for (int i = 0; i < b.getNumSamples(); ++i) {
      const float t = time.getNextValue();
      float wet[2] {};
      for (int c = 0; c < b.getNumChannels(); ++c) wet[c] = delay.popSample(c, t);
      if (cross) { // mono send into the left line, repeats bounce between sides
        delay.pushSample(0, 0.5f * (b.getSample(0,i) + b.getSample(1,i)) + wet[1] * fb);
        delay.pushSample(1, wet[0] * fb);
      } else
        for (int c = 0; c < b.getNumChannels(); ++c) delay.pushSample(c, b.getSample(c,i) + wet[c] * fb);
      for (int c = 0; c < b.getNumChannels(); ++c) b.addSample(c, i, wet[c] * mix);
    }
  }
  void chorus(AudioBuffer<float>& b) { // dry path is untouched in time, so no added latency
    const float rate = v(8,0), depth = v(8,1), mix = v(8,2);
    const float ms = (float) sr * 0.001f;
    for (int i = 0; i < b.getNumSamples(); ++i) {
      for (int c = 0; c < b.getNumChannels(); ++c) {
        const float lfo = (float) std::sin(phase + c * MathConstants<double>::halfPi);
        auto* d = b.getWritePointer(c);
        wobble.pushSample(c, d[i]);
        const float wet = wobble.popSample(c, (8.0f + depth * lfo) * ms);
        d[i] = d[i] * (1.0f - 0.5f * mix) + wet * 0.5f * mix;
      }
      phase = std::fmod(phase + MathConstants<double>::twoPi * rate / sr, MathConstants<double>::twoPi);
    }
  }
  float coeff(float ms) const { return std::exp(-1.0f / (ms * 0.001f * (float) sr)); }
  float peak(const AudioBuffer<float>& b, int i) const {
    float a = 0;
    for (int c = 0; c < b.getNumChannels(); ++c) a = jmax(a, std::abs(b.getSample(c,i)));
    return a;
  }
  void scale(AudioBuffer<float>& b, int i, float g) {
    for (int c = 0; c < b.getNumChannels(); ++c) b.setSample(c, i, b.getSample(c,i) * g);
  }
  void gate(AudioBuffer<float>& b) { // lowers the level between phrases
    const float open = Decibels::decibelsToGain(v(9,0)), shut = Decibels::decibelsToGain(-v(9,1));
    const float rel = coeff(v(9,2)), att = coeff(2.0f);
    for (int i = 0; i < b.getNumSamples(); ++i) {
      gateEnv = jmax(peak(b,i), gateEnv * rel);
      const float target = gateEnv > open ? 1.0f : shut;
      gateGain = target + (target > gateGain ? att : rel) * (gateGain - target);
      scale(b, i, gateGain);
    }
  }
  void limit(AudioBuffer<float>& b) { // instant attack, so no lookahead delay
    const float drv = Decibels::decibelsToGain(v(10,0)), top = Decibels::decibelsToGain(v(10,1)), rel = coeff(v(10,2));
    for (int i = 0; i < b.getNumSamples(); ++i) {
      const float a = peak(b,i) * drv, need = a > top ? top / a : 1.0f;
      limitGain = jmin(need, 1.0f + rel * (limitGain - 1.0f));
      scale(b, i, drv * limitGain);
    }
  }
  void flanger(AudioBuffer<float>& b) {
    const float depth = v(12,1), mix = v(12,2), ms = (float) sr * 0.001f;
    for (int i = 0; i < b.getNumSamples(); ++i) {
      const float t = (1.0f + depth * (0.5f + 0.5f * (float) std::sin(flangePhase))) * ms;
      for (int c = 0; c < b.getNumChannels(); ++c) {
        const float x = b.getSample(c,i), wet = flange.popSample(c, t);
        flange.pushSample(c, x + wet * 0.5f);
        b.setSample(c, i, x * (1.0f - 0.5f * mix) + wet * 0.5f * mix);
      }
      flangePhase = std::fmod(flangePhase + MathConstants<double>::twoPi * v(12,0) / sr, MathConstants<double>::twoPi);
    }
  }
  void doubler(AudioBuffer<float>& b) { // a differently delayed copy on each side
    const float spread = v(13,0), drift = v(13,1), mix = v(13,2), ms = (float) sr * 0.001f;
    for (int i = 0; i < b.getNumSamples(); ++i) {
      for (int c = 0; c < b.getNumChannels(); ++c) {
        const float t = (spread * (c == 0 ? 1.0f : 1.4f) + drift * (float) std::sin(twinPhase + 2.0 * c)) * ms;
        const float x = b.getSample(c,i);
        twin.pushSample(c, x);
        b.setSample(c, i, x + twin.popSample(c, t) * mix);
      }
      twinPhase = std::fmod(twinPhase + MathConstants<double>::twoPi * 0.4 / sr, MathConstants<double>::twoPi);
    }
  }
  void clip(AudioBuffer<float>& b) {
    const float g = Decibels::decibelsToGain(v(7,0)), top = Decibels::decibelsToGain(v(7,1)), mix = v(7,2);
    for (int c = 0; c < b.getNumChannels(); ++c) { auto* d = b.getWritePointer(c);
      for (int i = 0; i < b.getNumSamples(); ++i) {
        const float x = d[i] * g; d[i] = x * (1 - mix) + mix * jlimit(-top, top, x); } }
  }
};

// Factory presets: only values that differ from the defaults.
struct Change { int m, k; float v; };
struct Preset { const char* name; std::vector<Change> changes; std::vector<int> off; uint64 order; bool ping; };
static const std::vector<Preset> presets = {
  {"Clean lead", {}, {8}, defaultOrder, false},
  {"Rage (bright, crushed)", {{0,0,130},{2,0,-30},{2,1,8},{2,2,9},{3,0,4},{3,1,6},{4,0,18},{4,1,0.55f},{5,2,0.08f},{6,2,0.08f},{7,0,3}}, {8}, defaultOrder, false},
  {"Dark melodic (wet)", {{2,0,-26},{2,1,6},{2,2,7},{3,0,1},{3,1,4},{3,2,1},{5,0,420},{5,1,0.4f},{5,2,0.22f},{6,0,0.8f},{6,2,0.28f}}, {8}, defaultOrder, false},
  // Comp > Drive > De-ess > Chorus > Delay > Reverb, then Clip as the output level
  {"Warm vocal (from screenshot)", {{2,0,-22},{2,1,3},{2,2,4},{4,0,4},{4,1,0.4f},{4,2,0},{1,0,-22},{1,2,12},
    {8,0,0.5f},{8,1,2},{8,2,0.35f},{5,0,250},{5,1,0.6f},{5,2,0.13f},{6,0,0.85f},{6,1,0.5f},{6,2,0.22f},{7,0,-5},{7,1,-1}},
    {0,3}, 0xDCBA9307658142ULL, true}
};

class Editor : public AudioProcessorEditor, private Timer {
  struct Strip : public Component {
    ToggleButton power, bounce {"Ping-pong"}; std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> ba; TextButton left {"<"}, right {">"}; Slider s[3]; Label l[3];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> pa;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> sa[3];
    void paint(Graphics& g) override { g.setColour(Colour(0xffe8e4d8)); g.fillRoundedRectangle(getLocalBounds().toFloat(), 4); }
    void resized() override {
      auto r = getLocalBounds().reduced(6);
      power.setBounds(r.removeFromTop(28));
      auto nav = r.removeFromBottom(24);
      left.setBounds(nav.removeFromLeft(nav.getWidth()/2).reduced(2,0)); right.setBounds(nav.reduced(2,0));
      if (bounce.getParentComponent() != nullptr) bounce.setBounds(r.removeFromBottom(26));
      for (int k = 0; k < 3; ++k) { auto a = r.removeFromTop(82); l[k].setBounds(a.removeFromTop(18)); s[k].setBounds(a); }
    }
  };
  VoxLane& proc; Strip strips[N]; ComboBox menu; Label title; uint64 shown = 0; LookAndFeel_V4 lf;
  void set(const String& id, float value) {
    auto* q = proc.state.getParameter(id);
    q->beginChangeGesture(); q->setValueNotifyingHost(q->convertTo0to1(value)); q->endChangeGesture();
  }
  void load(int i) {
    for (int m = 0; m < N; ++m) { set(onId(m), m < 9); for (int k = 0; k < 3; ++k) set(pid(m,k), mods[m].k[k].def); }
    const auto& pr = presets[(size_t) i];
    for (auto& c : pr.changes) set(pid(c.m, c.k), c.v);
    for (int m : pr.off) set(onId(m), 0);
    set("pingpong", pr.ping ? 1.0f : 0.0f);
    proc.order = pr.order; proc.updateHostDisplay(AudioProcessor::ChangeDetails().withNonParameterStateChanged(true));
    resized();
  }
  void move(int m, int step) {
    uint64 o = proc.order; int i = 0;
    while (((o >> (4*i)) & 15) != (uint64) m) ++i;
    const int j = i + step; if (j < 0 || j >= N) return;
    const uint64 other = (o >> (4*j)) & 15;
    o &= ~((15ULL << (4*i)) | (15ULL << (4*j)));
    o |= (other << (4*i)) | ((uint64) m << (4*j));
    proc.order = o; proc.updateHostDisplay(AudioProcessor::ChangeDetails().withNonParameterStateChanged(true));
    resized();
  }
  void timerCallback() override { if (shown != proc.order.load()) resized(); }
public:
  explicit Editor(VoxLane& pr) : AudioProcessorEditor(pr), proc(pr) {
    const Colour ink(0xff12343b), gold(0xfff2b134);
    lf.setColour(Slider::rotarySliderFillColourId, gold); lf.setColour(Slider::thumbColourId, ink);
    lf.setColour(Slider::rotarySliderOutlineColourId, Colour(0xffb9b4a5));
    lf.setColour(Slider::textBoxTextColourId, ink); lf.setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
    lf.setColour(Label::textColourId, ink); lf.setColour(ToggleButton::textColourId, ink);
    lf.setColour(ToggleButton::tickColourId, ink); lf.setColour(ToggleButton::tickDisabledColourId, ink);
    lf.setColour(TextButton::buttonColourId, ink);
    setLookAndFeel(&lf);
    title.setText("VoxLane", dontSendNotification); title.setFont(FontOptions(28.0f, Font::bold));
    title.setColour(Label::textColourId, gold); addAndMakeVisible(title);
    for (int i = 0; i < (int) presets.size(); ++i) menu.addItem(presets[(size_t) i].name, i + 1);
    menu.setTextWhenNothingSelected("Load a preset");
    menu.onChange = [this] { if (menu.getSelectedId() > 0) load(menu.getSelectedId() - 1); };
    addAndMakeVisible(menu);
    for (int m = 0; m < N; ++m) { auto& st = strips[m]; addAndMakeVisible(st);
      st.power.setButtonText(mods[m].name); st.addAndMakeVisible(st.power);
      st.pa = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(proc.state, onId(m), st.power);
      for (int k = 0; k < 3; ++k) {
        st.s[k].setSliderStyle(Slider::RotaryHorizontalVerticalDrag); st.s[k].setTextBoxStyle(Slider::TextBoxBelow, false, 70, 18);
        st.l[k].setText(mods[m].k[k].name, dontSendNotification); st.l[k].setJustificationType(Justification::centred);
        st.addAndMakeVisible(st.l[k]); st.addAndMakeVisible(st.s[k]);
        st.sa[k] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(proc.state, pid(m,k), st.s[k]);
      }
      st.left.onClick = [this, m] { move(m, -1); }; st.right.onClick = [this, m] { move(m, 1); };
      st.addAndMakeVisible(st.left); st.addAndMakeVisible(st.right);
    }
    auto& echoStrip = strips[5]; echoStrip.addAndMakeVisible(echoStrip.bounce);
    echoStrip.ba = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(proc.state, "pingpong", echoStrip.bounce);
    setSize(1000, 730); startTimerHz(10);
  }
  ~Editor() override { setLookAndFeel(nullptr); }
  void paint(Graphics& g) override { g.fillAll(Colour(0xff12343b)); }
  void resized() override {
    auto r = getLocalBounds().reduced(8);
    auto head = r.removeFromTop(44); title.setBounds(head.removeFromLeft(200)); menu.setBounds(head.removeFromRight(260).reduced(0,8));
    r.removeFromTop(6);
    shown = proc.order.load();
    const int perRow = (N + 1) / 2, w = r.getWidth() / perRow, h = r.getHeight() / 2;
    for (int i = 0; i < N; ++i)
      strips[(shown >> (4*i)) & 15].setBounds(Rectangle<int>(r.getX() + (i % perRow) * w, r.getY() + (i / perRow) * h, w, h).reduced(3));
  }
};
AudioProcessorEditor* VoxLane::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new VoxLane(); }
