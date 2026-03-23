#include "plugin.hpp"

Plugin* pluginInstance;
Model* modelDrumPattern;

struct DrumPattern : Module {
	static const int N_VOICES  = 7;
	static const int MAX_STEPS = 16;

	enum ParamIds {
		PATTERN_LENGTH_PARAM,
		SWING_PARAM,
		FILL_LENGTH_PARAM,
		FILL_DENSITY_PARAM,
		CLOCK_DIV_PARAM,
		GATE_LENGTH_PARAM,
		RANDOMIZE_FILL_PARAM,
		RANDOMIZE_PATTERN_PARAM,
		STEP_PARAM,
		NUM_PARAMS = STEP_PARAM + N_VOICES * MAX_STEPS
	};
	enum InputIds {
		CLOCK_INPUT,
		FILL_INPUT,
		RESET_INPUT,
		RAND_FILL_INPUT,
		RAND_PATTERN_INPUT,
		NUM_INPUTS
	};
	enum OutputIds {
		KICK_OUTPUT,
		SNARE_OUTPUT,
		HH_CLOSED_OUTPUT,
		HH_OPEN_OUTPUT,
		TOM1_OUTPUT,
		TOM2_OUTPUT,
		PERC_OUTPUT,
		CLOCK_OUTPUT,
		NUM_OUTPUTS
	};
	enum LightIds {
		STEP_LIGHT,
		POS_LIGHT = STEP_LIGHT + N_VOICES * MAX_STEPS,
		NUM_LIGHTS = POS_LIGHT + MAX_STEPS
	};

	// Playback state
	int  step           = 0;
	int  clockCounter   = 0;
	bool inFill         = false;
	int  fillStepsRemaining = 0;
	float gateTimers[N_VOICES] = {};
	float clockOutTimer = 0.f;

	// Edge detection
	bool prevClock = false;
	bool prevReset = false;

	// Swing / clock-period tracking
	float clockPeriod       = 0.5f;
	float timeSinceLastClock = 0.f;
	bool  pendingStep  = false;
	float pendingDelay = 0.f;

	// Last-fired step (for position light)
	int lastFiredStep = 0;

	// Stored fill pattern — randomised by the RAND button
	bool fillPattern[N_VOICES][MAX_STEPS] = {};
	bool prevRandFill    = false;
	bool prevRandPattern = false;


	DrumPattern() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);

		configParam(PATTERN_LENGTH_PARAM, 1.f, 16.f, 16.f, "Pattern length", " steps");
		configParam(SWING_PARAM,          0.f, 0.5f,  0.f, "Swing");
		configParam(FILL_LENGTH_PARAM,    1.f, 16.f,  4.f, "Fill length", " steps");
		configParam(FILL_DENSITY_PARAM,   0.f,  1.f, 0.8f, "Fill density");
		configParam(CLOCK_DIV_PARAM,      1.f,  8.f,  1.f, "Clock divide");
		configParam(GATE_LENGTH_PARAM,    1.f, 100.f, 20.f, "Gate length", " ms");
		configParam(RANDOMIZE_FILL_PARAM,    0.f, 1.f, 0.f, "Randomize fill pattern");
		configParam(RANDOMIZE_PATTERN_PARAM, 0.f, 1.f, 0.f, "Randomize drum pattern");

		configInput(CLOCK_INPUT,        "Clock");
		configInput(FILL_INPUT,         "Fill trigger");
		configInput(RESET_INPUT,        "Reset");
		configInput(RAND_FILL_INPUT,    "Randomize fill trigger");
		configInput(RAND_PATTERN_INPUT, "Randomize pattern trigger");

		configOutput(KICK_OUTPUT,     "Kick");
		configOutput(SNARE_OUTPUT,    "Snare");
		configOutput(HH_CLOSED_OUTPUT,"Hi-hat closed");
		configOutput(HH_OPEN_OUTPUT,  "Hi-hat open");
		configOutput(TOM1_OUTPUT,     "Tom 1");
		configOutput(TOM2_OUTPUT,     "Tom 2");
		configOutput(PERC_OUTPUT,     "Perc / Clap");
		configOutput(CLOCK_OUTPUT,    "Clock thru");

		for (int v = 0; v < N_VOICES; v++) {
			for (int s = 0; s < MAX_STEPS; s++) {
				configSwitch(STEP_PARAM + v * MAX_STEPS + s, 0.f, 1.f, 0.f, "Step", {"Off", "On"});
			}
		}

		// Seed the fill pattern so fills work out-of-the-box
		randomizeFillPattern();
	}

	void randomizeFillPattern() {
		static const float density[N_VOICES] = {
			0.30f, // kick  – sparse
			0.25f, // snare – sparse
			0.65f, // hh-c  – dense
			0.25f, // hh-o  – sparse
			0.30f, // tom1
			0.30f, // tom2
			0.30f, // perc
		};
		for (int v = 0; v < N_VOICES; v++)
			for (int s = 0; s < MAX_STEPS; s++)
				fillPattern[v][s] = random::uniform() < density[v];
	}

	void randomizePattern() {
		static const float density[N_VOICES] = {
			0.25f, // kick  – sparse
			0.15f, // snare – sparse
			0.50f, // hh-c  – medium
			0.15f, // hh-o  – sparse
			0.15f, // tom1
			0.15f, // tom2
			0.15f, // perc
		};
		for (int v = 0; v < N_VOICES; v++)
			for (int s = 0; s < MAX_STEPS; s++)
				params[STEP_PARAM + v * MAX_STEPS + s].setValue(
					random::uniform() < density[v] ? 1.f : 0.f);
	}

	json_t* toJson() override {
		json_t* rootJ = Module::toJson();
		json_t* fillJ = json_array();
		for (int v = 0; v < N_VOICES; v++)
			for (int s = 0; s < MAX_STEPS; s++)
				json_array_append_new(fillJ, json_boolean(fillPattern[v][s]));
		json_object_set_new(rootJ, "fillPattern", fillJ);
		return rootJ;
	}

	void fromJson(json_t* rootJ) override {
		Module::fromJson(rootJ);
		json_t* fillJ = json_object_get(rootJ, "fillPattern");
		if (fillJ) {
			for (int v = 0; v < N_VOICES; v++)
				for (int s = 0; s < MAX_STEPS; s++) {
					json_t* j = json_array_get(fillJ, v * MAX_STEPS + s);
					if (j) fillPattern[v][s] = json_boolean_value(j);
				}
		}
	}

	// Fire gates for the current step then advance the step counter.
	void fireCurrentStep(const ProcessArgs& args) {
		int   patternLen       = clamp((int)std::round(params[PATTERN_LENGTH_PARAM].getValue()), 1, MAX_STEPS);
		float gateLengthSecs   = std::max(0.001f, params[GATE_LENGTH_PARAM].getValue() * 0.001f);
		bool  isFill           = inFill && fillStepsRemaining > 0;
		float fillDensity      = clamp(params[FILL_DENSITY_PARAM].getValue(), 0.f, 1.f);

		for (int v = 0; v < N_VOICES; v++) {
			bool fire = isFill
				? (fillPattern[v][step] && random::uniform() < fillDensity)
				: (params[STEP_PARAM + v * MAX_STEPS + step].getValue() >= 0.5f);
			if (fire)
				gateTimers[v] = gateLengthSecs;
		}

		clockOutTimer  = gateLengthSecs;
		lastFiredStep  = step;

		step++;
		if (step >= patternLen)
			step = 0;

		if (isFill) {
			fillStepsRemaining--;
			if (fillStepsRemaining <= 0)
				inFill = false;
		}
	}

	void process(const ProcessArgs& args) override {
		bool clockHigh = inputs[CLOCK_INPUT].isConnected() && inputs[CLOCK_INPUT].getVoltage() >= 1.f;
		bool fillHigh  = inputs[FILL_INPUT].isConnected()  && inputs[FILL_INPUT].getVoltage()  >= 1.f;
		bool resetHigh = inputs[RESET_INPUT].isConnected() && inputs[RESET_INPUT].getVoltage() >= 1.f;

		bool clockRising = clockHigh && !prevClock;
		bool resetRising = resetHigh && !prevReset;

		if (resetRising) {
			step               = 0;
			clockCounter       = 0;
			inFill             = false;
			fillStepsRemaining = 0;
			pendingStep        = false;
		}

		// Randomize fill pattern on button press or CV trigger
		bool randFillHigh = params[RANDOMIZE_FILL_PARAM].getValue() > 0.5f
		                 || (inputs[RAND_FILL_INPUT].isConnected() && inputs[RAND_FILL_INPUT].getVoltage() >= 1.f);
		if (randFillHigh && !prevRandFill)
			randomizeFillPattern();
		prevRandFill = randFillHigh;

		// Randomize drum pattern on button press or CV trigger
		bool randPatternHigh = params[RANDOMIZE_PATTERN_PARAM].getValue() > 0.5f
		                    || (inputs[RAND_PATTERN_INPUT].isConnected() && inputs[RAND_PATTERN_INPUT].getVoltage() >= 1.f);
		if (randPatternHigh && !prevRandPattern)
			randomizePattern();
		prevRandPattern = randPatternHigh;

		// Track clock period for swing timing
		timeSinceLastClock += args.sampleTime;

		if (clockRising) {
			// Cancel any still-pending swung step before advancing
			if (pendingStep) {
				pendingStep = false;
				fireCurrentStep(args);
			}

			if (timeSinceLastClock < 10.f)
				clockPeriod = timeSinceLastClock;
			timeSinceLastClock = 0.f;

			int div = std::max(1, (int)std::round(params[CLOCK_DIV_PARAM].getValue()));
			clockCounter = (clockCounter + 1) % div;

			if (clockCounter == 0) {
				// Start fill if fill gate is high and we're not already filling
				if (fillHigh && !inFill) {
					inFill             = true;
					fillStepsRemaining = clamp((int)std::round(params[FILL_LENGTH_PARAM].getValue()), 1, MAX_STEPS);
				}

				// Apply swing: delay odd steps
				float swing      = params[SWING_PARAM].getValue();
				bool  isOddStep  = (step % 2 == 1);

				if (swing > 0.f && isOddStep) {
					pendingStep  = true;
					pendingDelay = swing * clockPeriod;
				} else {
					fireCurrentStep(args);
				}
			}
		}

		// Flush a pending swung step when its delay expires
		if (pendingStep) {
			pendingDelay -= args.sampleTime;
			if (pendingDelay <= 0.f) {
				pendingStep = false;
				fireCurrentStep(args);
			}
		}

		prevClock = clockHigh;
		prevReset = resetHigh;

		// Gate outputs
		for (int v = 0; v < N_VOICES; v++) {
			if (gateTimers[v] > 0.f) {
				outputs[v].setVoltage(10.f);
				gateTimers[v] -= args.sampleTime;
			} else {
				outputs[v].setVoltage(0.f);
			}
		}

		if (clockOutTimer > 0.f) {
			outputs[CLOCK_OUTPUT].setVoltage(10.f);
			clockOutTimer -= args.sampleTime;
		} else {
			outputs[CLOCK_OUTPUT].setVoltage(0.f);
		}

		// Sync step lights — VCVLightLatch reads module->lights[] for display
		for (int v = 0; v < N_VOICES; v++) {
			for (int s = 0; s < MAX_STEPS; s++) {
				int idx = v * MAX_STEPS + s;
				lights[STEP_LIGHT + idx].setBrightness(
					params[STEP_PARAM + idx].getValue() > 0.5f ? 1.f : 0.f);
			}
		}

		// Position lights (show last-fired step)
		for (int i = 0; i < MAX_STEPS; i++)
			lights[POS_LIGHT + i].setBrightness(i == lastFiredStep ? 1.f : 0.f);
	}
};

// ---------------------------------------------------------------------------
// Programmatic panel — drawn entirely with NanoVG, no SVG needed.
// ---------------------------------------------------------------------------
struct DrummerPanel : Widget {

	static constexpr float PW = 180.f; // panel width  mm
	static constexpr float PH = 128.5f; // panel height mm

	// Convenience: mm → px scalar (single-axis)
	static float px(float mm) { return mm2px(mm); }

	// Per-voice accent colours
	static NVGcolor voiceColor(int v) {
		switch (v) {
			case 0: return nvgRGB(220,  80,  80); // kick  – red
			case 1: return nvgRGB(220, 140,  60); // snare – orange
			case 2: return nvgRGB(210, 210,  50); // hh-c  – yellow
			case 3: return nvgRGB( 60, 210,  90); // hh-o  – green
			case 4: return nvgRGB( 60, 190, 220); // tom1  – cyan
			case 5: return nvgRGB( 90, 100, 220); // tom2  – blue
			default:return nvgRGB(180,  80, 220); // perc  – purple
		}
	}

	void draw(const DrawArgs& args) override {
		if (!APP || !APP->window) return;

		// ---- background ------------------------------------------------
		nvgBeginPath(args.vg);
		nvgRect(args.vg, 0, 0, box.size.x, box.size.y);
		nvgFillColor(args.vg, nvgRGB(0x2a, 0x2a, 0x2a));
		nvgFill(args.vg);

		// ---- inner panel face ------------------------------------------
		float inset = 4.f;
		nvgBeginPath(args.vg);
		nvgRoundedRect(args.vg, inset, inset,
			box.size.x - 2.f * inset, box.size.y - 2.f * inset, 5.f);
		nvgFillColor(args.vg, nvgRGB(0x22, 0x22, 0x22));
		nvgFill(args.vg);
		nvgStrokeColor(args.vg, nvgRGB(0x33, 0x33, 0x33));
		nvgStrokeWidth(args.vg, 1.f);
		nvgStroke(args.vg);

		// ---- load font -------------------------------------------------
		std::shared_ptr<Font> font = APP->window->loadFont(
			asset::system("res/fonts/ShareTechMono-Regular.ttf"));
		if (!font) return;
		nvgFontFaceId(args.vg, font->handle);
		nvgTextAlign(args.vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		// ---- title -----------------------------------------------------
		nvgFontSize(args.vg, 11.f);
		nvgFillColor(args.vg, nvgRGB(0xff, 0xff, 0xff));
		nvgText(args.vg, box.size.x * 0.5f, px(5.f), "RIDDIM", nullptr);

		// ---- separator helper ------------------------------------------
		auto sep = [&](float ymm) {
			nvgBeginPath(args.vg);
			nvgMoveTo(args.vg, px(2.f),        px(ymm));
			nvgLineTo(args.vg, px(PW - 2.f),   px(ymm));
			nvgStrokeColor(args.vg, nvgRGB(0x44, 0x44, 0x44));
			nvgStrokeWidth(args.vg, 0.8f);
			nvgStroke(args.vg);
		};

		// ---- input labels ----------------------------------------------
		nvgFontSize(args.vg, 7.5f);
		nvgFillColor(args.vg, nvgRGB(0x88, 0x88, 0x88));
		const char* inputLabels[] = {"CLK","FILL","RST"};
		float inputX[] = {8.f, 22.f, 36.f};
		for (int i = 0; i < 3; i++)
			nvgText(args.vg, px(inputX[i]), px(17.5f), inputLabels[i], nullptr);

		// ---- knob labels -----------------------------------------------
		const char* knobLabels[] = {"LEN","SWING","DIV","GATE","F.LEN","F.DNS"};
		float knobX[] = {58.f, 72.f, 86.f, 100.f, 114.f, 128.f};
		for (int i = 0; i < 6; i++)
			nvgText(args.vg, px(knobX[i]), px(17.5f), knobLabels[i], nullptr);

		// ---- RANDOM sidebar -------------------------------------------
		// full-height vertical separator
		nvgBeginPath(args.vg);
		nvgMoveTo(args.vg, px(153.f), px(8.f));
		nvgLineTo(args.vg, px(153.f), px(107.f));
		nvgStrokeColor(args.vg, nvgRGB(0x44, 0x44, 0x44));
		nvgStrokeWidth(args.vg, 0.8f);
		nvgStroke(args.vg);

		// section header in top bar
		nvgFontSize(args.vg, 6.5f);
		nvgFillColor(args.vg, nvgRGB(0xb0, 0x70, 0xff));
		nvgTextAlign(args.vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
		nvgText(args.vg, px(166.f), px(12.f), "RANDOM", nullptr);

		// F.RND group labels
		nvgFontSize(args.vg, 7.5f);
		nvgFillColor(args.vg, nvgRGB(0x88, 0x88, 0x88));
		nvgText(args.vg, px(166.f), px(38.f), "F.RND", nullptr);
		nvgText(args.vg, px(166.f), px(55.f), "TRIG",  nullptr);

		// mid-section divider
		nvgBeginPath(args.vg);
		nvgMoveTo(args.vg, px(156.f), px(68.f));
		nvgLineTo(args.vg, px(176.f), px(68.f));
		nvgStrokeColor(args.vg, nvgRGB(0x44, 0x44, 0x44));
		nvgStrokeWidth(args.vg, 0.5f);
		nvgStroke(args.vg);

		// P.RND group labels
		nvgFontSize(args.vg, 7.5f);
		nvgFillColor(args.vg, nvgRGB(0x88, 0x88, 0x88));
		nvgText(args.vg, px(166.f), px(74.f), "P.RND", nullptr);
		nvgText(args.vg, px(166.f), px(91.f), "TRIG",  nullptr);

		sep(20.5f);  // below controls row

		// ---- step number labels ----------------------------------------
		nvgFontSize(args.vg, 6.5f);
		nvgFillColor(args.vg, nvgRGB(0x55, 0x55, 0x66));
		for (int s = 0; s < DrumPattern::MAX_STEPS; s++) {
			char buf[4];
			snprintf(buf, sizeof(buf), "%d", s + 1);
			nvgText(args.vg, px(14.f + s * 9.f), px(25.f), buf, nullptr);
		}

		// ---- voice row backgrounds + labels ----------------------------
		const char* voiceNames[] = {"KCK","SNR","HHC","HHO","TM1","TM2","PRC"};
		for (int v = 0; v < DrumPattern::N_VOICES; v++) {
			float cy = 30.f + v * 11.f;
			NVGcolor col = voiceColor(v);

			nvgBeginPath(args.vg);
			nvgRect(args.vg, px(13.f), px(cy - 4.2f), px(138.f), px(8.4f));
			nvgFillColor(args.vg, nvgRGBAf(col.r, col.g, col.b, 0.08f));
			nvgFill(args.vg);

			nvgFontSize(args.vg, 7.5f);
			nvgFillColor(args.vg, col);
			nvgText(args.vg, px(7.f), px(cy), voiceNames[v], nullptr);
		}

		sep(107.f);  // above output row

		// ---- output labels ---------------------------------------------
		nvgFontSize(args.vg, 7.5f);
		const char* outLabels[] = {"KCK","SNR","HHC","HHO","TM1","TM2","PRC","CLK"};
		float outX[] = {14.f, 30.f, 46.f, 62.f, 78.f, 94.f, 110.f, 126.f};
		for (int i = 0; i < 8; i++) {
			nvgFillColor(args.vg, i < 7 ? voiceColor(i) : nvgRGB(0x88, 0x88, 0x88));
			nvgText(args.vg, px(outX[i]), px(122.f), outLabels[i], nullptr);
		}

		// ---- VONK brand (centred, split colour) ------------------------
		nvgFontSize(args.vg, 7.f);
		nvgTextAlign(args.vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
		float vkBounds[4];
		nvgTextBounds(args.vg, 0, 0, "VON",  nullptr, vkBounds);
		float vonWidth  = vkBounds[2] - vkBounds[0];
		nvgTextBounds(args.vg, 0, 0, "VONK", nullptr, vkBounds);
		float vonkWidth = vkBounds[2] - vkBounds[0];
		float vkX = box.size.x / 2.f - vonkWidth / 2.f;
		float vkY = px(125.5f);
		nvgFillColor(args.vg, nvgRGB(0xf4, 0xf5, 0xf7));
		nvgText(args.vg, vkX,            vkY, "VON", nullptr);
		nvgFillColor(args.vg, nvgRGB(0xc0, 0x84, 0xfc));
		nvgText(args.vg, vkX + vonWidth, vkY, "K",   nullptr);
	}
};

// ---------------------------------------------------------------------------
// Module widget
// ---------------------------------------------------------------------------
struct DrumPatternWidget : ModuleWidget {
	DrumPatternWidget(DrumPattern* module) {
		setModule(module);

		// Create panel and register it via setPanel() so ModuleWidget::panel
		// is non-null (VCV Rack dereferences it internally and crashes without it).
		// setPanel() also sets box.size from the panel's box.size.
		DrummerPanel* panel = createWidget<DrummerPanel>(Vec(0, 0));
		panel->box.size = mm2px(Vec(DrummerPanel::PW, DrummerPanel::PH));
		setPanel(panel);

		addChild(createWidget<ScrewSilver>(Vec(RACK_GRID_WIDTH, 0)));
		addChild(createWidget<ScrewSilver>(Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0)));
		addChild(createWidget<ScrewSilver>(Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
		addChild(createWidget<ScrewSilver>(Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));

		// Grid helpers
		auto bx = [](int i) { return 14.f + i * 9.f; };  // step col x (mm)
		auto by = [](int v) { return 30.f + v * 11.f; };  // voice row y (mm)

		// ---- Inputs (y=12mm) ------------------------------------------
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec( 8.f, 12.f)), module, DrumPattern::CLOCK_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(22.f, 12.f)), module, DrumPattern::FILL_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(36.f, 12.f)), module, DrumPattern::RESET_INPUT));

		// ---- Knobs (y=12mm) -------------------------------------------
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec( 58.f, 12.f)), module, DrumPattern::PATTERN_LENGTH_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec( 72.f, 12.f)), module, DrumPattern::SWING_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec( 86.f, 12.f)), module, DrumPattern::CLOCK_DIV_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec(100.f, 12.f)), module, DrumPattern::GATE_LENGTH_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec(114.f, 12.f)), module, DrumPattern::FILL_LENGTH_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(mm2px(Vec(128.f, 12.f)), module, DrumPattern::FILL_DENSITY_PARAM));

		// ---- RANDOM sidebar -------------------------------------------
		addParam(createParamCentered<VCVButton>   (mm2px(Vec(166.f, 46.f)), module, DrumPattern::RANDOMIZE_FILL_PARAM));
		addInput(createInputCentered<PJ301MPort>  (mm2px(Vec(166.f, 62.f)), module, DrumPattern::RAND_FILL_INPUT));
		addParam(createParamCentered<VCVButton>   (mm2px(Vec(166.f, 82.f)), module, DrumPattern::RANDOMIZE_PATTERN_PARAM));
		addInput(createInputCentered<PJ301MPort>  (mm2px(Vec(166.f, 99.f)), module, DrumPattern::RAND_PATTERN_INPUT));

		// ---- Position lights (y=22mm) ---------------------------------
		for (int s = 0; s < DrumPattern::MAX_STEPS; s++) {
			addChild(createLightCentered<TinyLight<RedLight>>(
				mm2px(Vec(bx(s), 22.f)), module, DrumPattern::POS_LIGHT + s));
		}

		// ---- Step buttons: 7 voices × 16 steps -----------------------
		for (int v = 0; v < DrumPattern::N_VOICES; v++) {
			for (int s = 0; s < DrumPattern::MAX_STEPS; s++) {
				int idx = v * DrumPattern::MAX_STEPS + s;
				addParam(createLightParamCentered<VCVLightLatch<MediumSimpleLight<GreenLight>>>(
					mm2px(Vec(bx(s), by(v))), module,
					DrumPattern::STEP_PARAM + idx,
					DrumPattern::STEP_LIGHT + idx));
			}
		}

		// ---- Outputs (y=116mm) ----------------------------------------
		float outX[] = {14.f, 30.f, 46.f, 62.f, 78.f, 94.f, 110.f, 126.f};
		int outIds[] = {
			DrumPattern::KICK_OUTPUT,
			DrumPattern::SNARE_OUTPUT,
			DrumPattern::HH_CLOSED_OUTPUT,
			DrumPattern::HH_OPEN_OUTPUT,
			DrumPattern::TOM1_OUTPUT,
			DrumPattern::TOM2_OUTPUT,
			DrumPattern::PERC_OUTPUT,
			DrumPattern::CLOCK_OUTPUT,
		};
		for (int i = 0; i < 8; i++)
			addOutput(createOutputCentered<PJ301MPort>(mm2px(Vec(outX[i], 116.f)), module, outIds[i]));
	}

	void appendContextMenu(Menu* menu) override {
		DrumPattern* module = dynamic_cast<DrumPattern*>(this->module);
		if (!module) return;

		struct Preset {
			const char* name;
			int   len;
			float gate;         // ms
			float swing;
			float fillDensity;
			int   fillLen;
			bool  steps[DrumPattern::N_VOICES][DrumPattern::MAX_STEPS];
		};

		static const Preset presets[] = {
			{
				"4-on-the-Floor", 16, 10.f, 0.f, 0.9f, 4,
				{{1,0,0,0,1,0,0,0,1,0,0,0,1,0,0,0},  // kick:  every beat
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  // hhc:   every 8th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Basic Rock", 16, 25.f, 0.f, 0.6f, 8,
				{{1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},  // kick:  beats 1 & 3
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  // hhc:   every 8th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Breakbeat", 16, 12.f, 0.1f, 0.8f, 4,
				{{1,0,0,1,0,0,0,0,0,1,0,1,0,0,0,0},  // kick:  syncopated
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  // hhc:   every 8th
				 {0,0,0,0,0,0,1,0,0,0,0,0,0,0,1,0},  // hho:   offbeat 8ths
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Boom Bap", 16, 20.f, 0.15f, 0.7f, 4,
				{{1,0,0,0,0,0,1,0,0,1,0,0,0,0,0,0},  // kick:  syncopated hip-hop
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  // hhc:   every 8th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Funk", 16, 12.f, 0.08f, 0.8f, 8,
				{{1,0,0,1,0,0,0,0,1,0,0,1,0,0,0,0},  // kick:  16th syncopation
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},  // hhc:   every 16th
				 {0,0,1,0,0,0,1,0,0,0,1,0,0,0,1,0},  // hho:   every other 8th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Reggae", 16, 35.f, 0.f, 0.5f, 4,
				{{0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},  // kick:  beat 3 only (one-drop)
				 {0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},  // snare: beat 3 with kick
				 {1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0},  // hhc:   every 8th
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // hho:   ska chop offbeats
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Drum & Bass", 16, 8.f, 0.f, 0.9f, 4,
				{{1,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0},  // kick:  2-step pattern
				 {0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0},  // snare: beats 2 & 4
				 {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},  // hhc:   every 16th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
			{
				"Trap", 16, 8.f, 0.05f, 0.85f, 8,
				{{1,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0},  // kick:  sparse half-time
				 {0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},  // snare: beat 3 (half-time)
				 {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},  // hhc:   16th roll
				 {0,0,0,1,0,0,0,1,0,0,0,1,0,0,0,1},  // hho:   every 4th 16th
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
				 {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}}
			},
		};

		auto applyPreset = [=](const Preset* p) {
			module->params[DrumPattern::PATTERN_LENGTH_PARAM].setValue(p->len);
			module->params[DrumPattern::GATE_LENGTH_PARAM].setValue(p->gate);
			module->params[DrumPattern::SWING_PARAM].setValue(p->swing);
			module->params[DrumPattern::FILL_DENSITY_PARAM].setValue(p->fillDensity);
			module->params[DrumPattern::FILL_LENGTH_PARAM].setValue(p->fillLen);
			module->params[DrumPattern::CLOCK_DIV_PARAM].setValue(1.f);
			for (int v = 0; v < DrumPattern::N_VOICES; v++) {
				for (int s = 0; s < DrumPattern::MAX_STEPS; s++) {
					module->params[DrumPattern::STEP_PARAM + v * DrumPattern::MAX_STEPS + s]
						.setValue(p->steps[v][s] ? 1.f : 0.f);
				}
			}
			module->step         = 0;
			module->clockCounter = 0;
			module->inFill       = false;
			module->pendingStep  = false;
		};

		menu->addChild(new MenuSeparator);
		menu->addChild(createMenuLabel("Presets"));
		menu->addChild(createMenuItem("4-on-the-Floor", "", [=]() { applyPreset(&presets[0]); }));
		menu->addChild(createMenuItem("Basic Rock",     "", [=]() { applyPreset(&presets[1]); }));
		menu->addChild(createMenuItem("Breakbeat",      "", [=]() { applyPreset(&presets[2]); }));
		menu->addChild(createMenuItem("Boom Bap",       "", [=]() { applyPreset(&presets[3]); }));
		menu->addChild(createMenuItem("Funk",           "", [=]() { applyPreset(&presets[4]); }));
		menu->addChild(createMenuItem("Reggae",         "", [=]() { applyPreset(&presets[5]); }));
		menu->addChild(createMenuItem("Drum & Bass",    "", [=]() { applyPreset(&presets[6]); }));
		menu->addChild(createMenuItem("Trap",           "", [=]() { applyPreset(&presets[7]); }));
	}
};

void init(Plugin* p) {
	pluginInstance = p;
	modelDrumPattern = createModel<DrumPattern, DrumPatternWidget>("Riddim");
	p->addModel(modelDrumPattern);
}
