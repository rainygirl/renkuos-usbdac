// renku-usbdac — route Haiku's default audio output to a USB DAC.
//
// Haiku's in-tree usb_audio driver publishes a USB Audio Class device
// as /dev/audio/hmulti/<name>, which the multi_audio media add-on turns
// into a live physical-output media node. However, the Media server's
// *default* output does not automatically switch when a DAC is plugged
// in. This tool talks to the Media Kit (BMediaRoster) to set the
// default output to the USB DAC node.
//
// Subcommands:
//   list         list physical audio output nodes
//   status       show the current default audio output
//   set-usb      find a USB DAC node and set it as the default output
//   set <id>     set a specific node id as the default output
//   watch        poll and switch whenever a USB DAC (dis)appears

#include <MediaRoster.h>
#include <MediaDefs.h>
#include <MediaNode.h>
#include <MediaAddOn.h>
#include <ParameterWeb.h>
#include <String.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint64 kOutputKinds = B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT;
static const int32  kMaxNodes    = 32;
static const int    kWatchPeriodSeconds = 1;
// How long to wait (microseconds) for media_server to actually wire
// the mixer up to a new default audio output before we re-assert the
// rate. If we rate-reassert before the connection exists, the
// renegotiation hits nothing and the eventual connection is left
// with a format mismatch — audible as "zipping" distortion on the
// first ever plug of a USB DAC this session.
static const bigtime_t kWaitForMixerConnectUs = 3 * 1000 * 1000; // 3 s


// Forward decls for the parameter-web helpers defined further down.
static BDiscreteParameter* FindRateParam(BParameterWeb* web);
static status_t SetRateOnNode(BMediaRoster* r, const media_node& node,
	int requestedHz, const char** outParamName);
static status_t BounceRateOnNode(BMediaRoster* r, const media_node& target,
	int targetHz);


static int
usage(const char* name)
{
	fprintf(stderr,
		"usage: %s <command> [args]\n"
		"\n"
		"  list              list physical audio output nodes\n"
		"  status            show the current default audio output\n"
		"  set-usb           set the USB DAC as the default audio output\n"
		"  set <id>          set node with given id as the default output\n"
		"  watch             daemon: switch to USB DAC whenever one appears\n"
		"  params [id]       dump a node's parameter web (default: USB DAC)\n"
		"  rates [id]        list available sample rates (default: USB DAC)\n"
		"  rate <hz> [id]    set sample rate on DAC *and* system mixer\n"
		"                    (id defaults to USB DAC; mixer always included)\n",
		name);
	return 2;
}


static BMediaRoster*
GetRoster()
{
	// BMediaRoster::Roster() lazily launches the media_server. On a
	// headless/boot path where it is not yet up this may block briefly.
	status_t err = B_OK;
	BMediaRoster* r = BMediaRoster::Roster(&err);
	if (r == NULL || err != B_OK) {
		fprintf(stderr, "renku-usbdac: cannot reach media_server: %s\n",
			strerror(err));
		return NULL;
	}
	return r;
}


static status_t
FetchOutputs(BMediaRoster* r, live_node_info* infos, int32* inOutCount)
{
	// Only physical audio output nodes — i.e. soundcards / DACs.
	return r->GetLiveNodes(infos, inOutCount, NULL, NULL, NULL, kOutputKinds);
}


// Node names get the hardware's self-reported description. Internal
// codecs on this platform surface as "Intel SOF ...", "HDA ...", "SOF ...".
// USB DACs almost always surface as the vendor/product string
// ("V6633", "ES9038Q2M", etc.) — essentially "anything else". So we
// classify USB-ness by *exclusion* of known internal prefixes rather
// than by a positive "contains usb" match.
static bool
IsInternalName(const char* name)
{
	if (name == NULL)
		return false;
	BString s(name);
	s.ToLower();
	const char* kInternalPrefixes[] = {
		"sof", "intel sof", "hda", "hd audio", "built-in", "builtin",
		"realtek", "analog devices", "cirrus", "conexant",
	};
	for (size_t i = 0; i < sizeof(kInternalPrefixes)
			/ sizeof(kInternalPrefixes[0]); i++) {
		if (s.FindFirst(kInternalPrefixes[i]) == 0)
			return true;
	}
	return false;
}


// True iff a USB Audio Class device is physically present on the bus.
//
// Earlier versions of this file scanned /dev/audio/hmulti/ for a "usb"
// entry, but that file is NOT removed on a clean hot-unplug on Haiku
// (observed on the SAVITECH V6633 + Jasper Lake XHCI combo): the
// kernel drops /dev/bus/usb/0/<n> and emits "usb hub 2: port 0:
// device removed", yet /dev/audio/hmulti/usb lingers until the next
// media_server restart. Trusting that file would make this tool
// believe the DAC is still around.
//
// listusb(1) prints the live USB tree straight from the usb stack, so
// it DOES reflect the physical state. We parse its -v output and look
// for an interface with class 0x01 (Audio). Any such interface means
// "a USB audio device is attached right now".
static bool
HasUsbAudioDevice()
{
	FILE* fp = popen("listusb -v 2>/dev/null", "r");
	if (fp == NULL)
		return false;
	char line[4096];
	bool found = false;
	while (fgets(line, sizeof(line), fp) != NULL) {
		// listusb -v prints e.g. "Class .............. 0x01 Audio ()"
		// for every Audio Class interface. Match conservatively so we
		// don't trip on arbitrary vendor strings that contain "Audio".
		if (strstr(line, "0x01 Audio") != NULL) {
			found = true;
			// Drain so pclose does not SIGPIPE listusb.
		}
	}
	pclose(fp);
	return found;
}


static int
PrintOutputs(BMediaRoster* r)
{
	live_node_info infos[kMaxNodes];
	int32 count = kMaxNodes;
	status_t err = FetchOutputs(r, infos, &count);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: GetLiveNodes: %s\n", strerror(err));
		return 1;
	}

	media_node current;
	bool haveCurrent = (r->GetAudioOutput(&current) == B_OK);

	bool usbPresent = HasUsbAudioDevice();
	printf("physical audio outputs (%" B_PRId32 "):\n", count);
	for (int32 i = 0; i < count; i++) {
		bool isCurrent = haveCurrent && current.node == infos[i].node.node;
		bool isInternal = IsInternalName(infos[i].name);
		// Mark as USB candidate when it is NOT a known internal codec
		// and a USB audio device file exists.
		bool isUsbCand = usbPresent && !isInternal;
		printf("  %c %c  id=%-4" B_PRId32 "  %s\n",
			isCurrent ? '*' : ' ',
			isUsbCand ? 'U' : ' ',
			infos[i].node.node,
			infos[i].name);
	}
	printf("\nlegend: '*' current default, 'U' USB DAC candidate\n");
	return 0;
}


static int
PrintStatus(BMediaRoster* r)
{
	media_node current;
	int32 inputId = -1;
	BString inputName;
	status_t err = r->GetAudioOutput(&current, &inputId, &inputName);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: GetAudioOutput: %s\n", strerror(err));
		return 1;
	}

	// Resolve the live_node_info for the current node to print its name.
	BString nodeName("(unknown)");
	live_node_info infos[kMaxNodes];
	int32 count = kMaxNodes;
	if (FetchOutputs(r, infos, &count) == B_OK) {
		for (int32 i = 0; i < count; i++) {
			if (infos[i].node.node == current.node) {
				nodeName = infos[i].name;
				break;
			}
		}
	}

	printf("default audio output: id=%" B_PRId32 "  %s\n",
		current.node, nodeName.String());
	if (inputId >= 0)
		printf("  input: id=%" B_PRId32 "  name=%s\n",
			inputId, inputName.String());
	return 0;
}


// Find a USB DAC node in `out`. Returns B_OK on success, B_ENTRY_NOT_FOUND
// if no USB-style physical output is live.
//
// Strategy: a USB DAC is present iff /dev/audio/hmulti/*usb* exists.
// Within the live physical-output node list, pick the first entry whose
// name is not a known internal-codec prefix. (The usb_audio driver and
// multi_audio together already guarantee that if the kernel device
// exists, a matching live node was also published.)
static status_t
FindUsbNode(BMediaRoster* r, media_node* out)
{
	if (!HasUsbAudioDevice())
		return B_ENTRY_NOT_FOUND;

	live_node_info infos[kMaxNodes];
	int32 count = kMaxNodes;
	status_t err = FetchOutputs(r, infos, &count);
	if (err != B_OK)
		return err;
	for (int32 i = 0; i < count; i++) {
		if (!IsInternalName(infos[i].name)) {
			*out = infos[i].node;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


// Find an internal-codec physical output (Intel SOF / HDA / Realtek /
// etc.). Used as the fallback destination when the USB DAC is unplugged.
static status_t
FindInternalNode(BMediaRoster* r, media_node* out)
{
	live_node_info infos[kMaxNodes];
	int32 count = kMaxNodes;
	status_t err = FetchOutputs(r, infos, &count);
	if (err != B_OK)
		return err;
	for (int32 i = 0; i < count; i++) {
		if (IsInternalName(infos[i].name)) {
			*out = infos[i].node;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


// Read the current sample rate of a node (if its parameter web exposes
// one) and return the rate in Hz. Returns 0 if the node has no rate
// parameter or the current item cannot be parsed. multi_audio exposes
// the rate as a BDiscreteParameter whose stored value is often a
// B_SR_* bitmask, so we recover Hz by looking at the matching item
// name rather than trusting the raw int32.
static int
ReadCurrentRateHz(BMediaRoster* r, const media_node& node)
{
	BParameterWeb* web = NULL;
	if (r->GetParameterWebFor(node, &web) != B_OK || web == NULL)
		return 0;
	BDiscreteParameter* rate = FindRateParam(web);
	if (rate == NULL) {
		delete web;
		return 0;
	}

	int32 val = 0;
	size_t sz = sizeof(val);
	bigtime_t when;
	int hz = 0;
	if (rate->GetValue(&val, &sz, &when) == B_OK) {
		int32 items = rate->CountItems();
		for (int32 i = 0; i < items; i++) {
			if (rate->ItemValueAt(i) == val) {
				const char* name = rate->ItemNameAt(i);
				if (name != NULL) {
					int parsed = atoi(name);
					if (strstr(name, "kHz") != NULL)
						parsed *= 1000;
					hz = parsed;
				}
				break;
			}
		}
		// Fallback: val itself might already be Hz.
		if (hz == 0 && val >= 8000 && val <= 768000)
			hz = val;
	}
	delete web;
	return hz;
}


static int
SetUsb(BMediaRoster* r)
{
	media_node usb;
	status_t err = FindUsbNode(r, &usb);
	if (err == B_ENTRY_NOT_FOUND) {
		fprintf(stderr,
			"renku-usbdac: no USB audio output node found.\n"
			"  Is the DAC plugged in? Does /dev/audio/hmulti/* list a\n"
			"  USB entry? Check 'listusb' and syslog for usb_audio.\n");
		return 1;
	}
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: FindUsbNode: %s\n", strerror(err));
		return 1;
	}
	err = r->SetAudioOutput(usb);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: SetAudioOutput: %s\n", strerror(err));
		return 1;
	}
	printf("default audio output switched to node id=%" B_PRId32 "\n",
		usb.node);

	// Important: Haiku's media_server, on a cold start where the DAC
	// is already present, sometimes leaves the mixer->DAC connection
	// in a state where the DAC's clock (384 kHz) and the format
	// media_server believes it is sending don't line up -- the
	// usb_audio driver prints "Rate mismatch on shared clock 1 ...
	// not reconciled" and output sounds grossly distorted. Bouncing
	// the DAC's sample-rate parameter through a different supported
	// rate and back forces a connection re-negotiation, which clears
	// that mismatch. The system mixer does NOT expose a sample-rate
	// control, so the mix rate itself cannot be changed here; it
	// tracks the DAC's output format automatically.
	int dacHz = ReadCurrentRateHz(r, usb);
	if (dacHz > 0) {
		status_t rErr = BounceRateOnNode(r, usb, dacHz);
		if (rErr == B_OK) {
			printf("DAC rate: bounced through a different rate and "
				"back to %d Hz (forces graph re-negotiation)\n", dacHz);
		} else {
			fprintf(stderr,
				"renku-usbdac: could not re-assert DAC rate (%s). "
				"If audio sounds distorted, run 'rate %d' manually.\n",
				strerror(rErr), dacHz);
		}
	} else {
		fprintf(stderr,
			"renku-usbdac: could not read DAC's current rate. If audio\n"
			"sounds distorted, inspect 'rates' and 'rate <hz>' manually.\n");
	}
	return 0;
}


static int
SetById(BMediaRoster* r, media_node_id id)
{
	media_node node;
	status_t err = r->GetNodeFor(id, &node);
	if (err != B_OK) {
		fprintf(stderr,
			"renku-usbdac: GetNodeFor(%" B_PRId32 "): %s\n",
			id, strerror(err));
		return 1;
	}
	err = r->SetAudioOutput(node);
	// GetNodeFor cloned the reference; release it either way.
	r->ReleaseNode(node);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: SetAudioOutput: %s\n", strerror(err));
		return 1;
	}
	printf("default audio output switched to node id=%" B_PRId32 "\n", id);
	return 0;
}


// --- Parameter web helpers ------------------------------------------------
//
// The audio sample rate that a multi_audio driver (and Haiku's system
// mixer) exposes is reachable through a BParameterWeb: a tree of named
// BParameterGroups each containing BParameters. The one we want has:
//   - Kind() == B_FREQUENCY, OR
//   - Name() containing "rate" (case-insensitive, catches "Sample rate",
//     "Frame rate", etc.)
// and Type() == B_DISCRETE_PARAMETER (soundcard rates are picked from
// a fixed list of supported values).


// Detect a rate-like BDiscreteParameter by looking at its items rather
// than its name: one or more items whose names parse to a sensible Hz
// value (e.g. "44100 Hz", "48 kHz"). This is language-independent —
// on Haiku, the multi_audio parameter names are localized (e.g. Korean
// "출력 주파수"), so a "contains 'rate'" check misses them. A single
// item is still accepted because the SOF internal codec on the
// Chromebook 3110 only exposes 48 kHz, and we still want to be able
// to re-assert that rate to force a graph renegotiation.
static bool
ItemsLookLikeRates(BDiscreteParameter* d)
{
	int32 items = d->CountItems();
	for (int32 i = 0; i < items; i++) {
		const char* name = d->ItemNameAt(i);
		if (name == NULL)
			continue;
		int hz = atoi(name);
		if (strstr(name, "kHz") != NULL)
			hz *= 1000;
		if (hz >= 8000 && hz <= 768000)
			return true;
	}
	return false;
}


// Does `s` look like it names an output rate parameter rather than an
// input one? We look for English hints and Korean 출력 (uchul-lyeok).
static bool
NameLooksLikeOutput(const char* s)
{
	if (s == NULL)
		return false;
	BString str(s);
	str.ToLower();
	if (str.FindFirst("output") >= 0 || str.FindFirst("out ") >= 0
			|| str.FindFirst("playback") >= 0 || str.FindFirst("dac") >= 0)
		return true;
	// U+CD9C "출" encoded as UTF-8: EC 9C 9C ... actually: EC B6 9C
	// Codepoint 0xCD9C -> UTF-8: 0xEC 0xB6 0x9C.
	if (strstr(s, "\xec\xb6\x9c") != NULL)
		return true;
	return false;
}


// Find the sample-rate BDiscreteParameter in `web`. Prefers output-side
// parameters when a node has both input and output rate pickers (like
// multi_audio soundcards). Returns NULL if the node does not expose
// any rate-like parameter.
static BDiscreteParameter*
FindRateParam(BParameterWeb* web)
{
	BDiscreteParameter* outputMatch = NULL;
	BDiscreteParameter* anyMatch = NULL;
	int32 count = web->CountParameters();
	for (int32 i = 0; i < count; i++) {
		BParameter* p = web->ParameterAt(i);
		if (p == NULL || p->Type() != BParameter::B_DISCRETE_PARAMETER)
			continue;
		BDiscreteParameter* d = dynamic_cast<BDiscreteParameter*>(p);
		if (d == NULL)
			continue;

		bool kindFreq = (p->Kind() != NULL
			&& strcmp(p->Kind(), B_FREQUENCY) == 0);
		if (!kindFreq && !ItemsLookLikeRates(d))
			continue;

		if (anyMatch == NULL)
			anyMatch = d;
		if (NameLooksLikeOutput(p->Name())) {
			outputMatch = d;
			break;
		}
	}
	return outputMatch != NULL ? outputMatch : anyMatch;
}


static const char*
ParamTypeName(BParameter::media_parameter_type t)
{
	switch (t) {
		case BParameter::B_NULL_PARAMETER:       return "null";
		case BParameter::B_DISCRETE_PARAMETER:   return "discrete";
		case BParameter::B_CONTINUOUS_PARAMETER: return "continuous";
		case BParameter::B_TEXT_PARAMETER:       return "text";
	}
	return "?";
}


static int
DumpParams(BMediaRoster* r, media_node_id id)
{
	media_node node;
	status_t err = r->GetNodeFor(id, &node);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: GetNodeFor(%" B_PRId32 "): %s\n",
			id, strerror(err));
		return 1;
	}
	BParameterWeb* web = NULL;
	err = r->GetParameterWebFor(node, &web);
	if (err != B_OK || web == NULL) {
		fprintf(stderr, "renku-usbdac: GetParameterWebFor: %s\n",
			strerror(err));
		r->ReleaseNode(node);
		return 1;
	}

	int32 count = web->CountParameters();
	printf("node id=%" B_PRId32 ", %" B_PRId32 " parameter(s):\n",
		id, count);
	for (int32 i = 0; i < count; i++) {
		BParameter* p = web->ParameterAt(i);
		if (p == NULL)
			continue;
		printf("  [%2" B_PRId32 "] type=%-10s kind=%-16s name=%s\n",
			i, ParamTypeName(p->Type()),
			p->Kind() ? p->Kind() : "(null)",
			p->Name() ? p->Name() : "(null)");
		if (p->Type() == BParameter::B_DISCRETE_PARAMETER) {
			BDiscreteParameter* d = dynamic_cast<BDiscreteParameter*>(p);
			if (d != NULL) {
				int32 items = d->CountItems();
				for (int32 j = 0; j < items; j++) {
					printf("        item[%" B_PRId32 "] value=%-10" B_PRId32
						" name=%s\n",
						j, d->ItemValueAt(j),
						d->ItemNameAt(j) ? d->ItemNameAt(j) : "");
				}
			}
		}
	}

	delete web;
	r->ReleaseNode(node);
	return 0;
}


static int
PrintRates(BMediaRoster* r, media_node_id id)
{
	media_node node;
	status_t err = r->GetNodeFor(id, &node);
	if (err != B_OK) {
		fprintf(stderr, "renku-usbdac: GetNodeFor: %s\n", strerror(err));
		return 1;
	}
	BParameterWeb* web = NULL;
	err = r->GetParameterWebFor(node, &web);
	if (err != B_OK || web == NULL) {
		fprintf(stderr, "renku-usbdac: GetParameterWebFor: %s\n",
			strerror(err));
		r->ReleaseNode(node);
		return 1;
	}
	BDiscreteParameter* rate = FindRateParam(web);
	if (rate == NULL) {
		fprintf(stderr,
			"renku-usbdac: node %" B_PRId32 " exposes no sample-rate "
			"parameter (try 'params')\n", id);
		delete web;
		r->ReleaseNode(node);
		return 1;
	}

	int32 currentValue = 0;
	size_t sz = sizeof(currentValue);
	bigtime_t when;
	bool haveCurrent = (rate->GetValue(&currentValue, &sz, &when) == B_OK);

	printf("sample rates for node %" B_PRId32 " (%s):\n",
		id, rate->Name() ? rate->Name() : "");
	int32 items = rate->CountItems();
	for (int32 i = 0; i < items; i++) {
		int32 val = rate->ItemValueAt(i);
		bool cur = haveCurrent && val == currentValue;
		printf("  %c  value=%-10" B_PRId32 "  %s\n",
			cur ? '*' : ' ', val,
			rate->ItemNameAt(i) ? rate->ItemNameAt(i) : "");
	}
	printf("\nNote: 'value' is what to pass to 'rate <hz>'. On multi_audio\n"
		"drivers this is either a Hz number (48000) or a B_SR_* bitmask\n"
		"(e.g. 0x100 = 48000). Both are mapped automatically on SetValue.\n");

	delete web;
	r->ReleaseNode(node);
	return 0;
}


// Set a sample rate on one node. `requestedHz` may either match an
// item's raw value (Hz number) or the item name after parsing. Returns
// B_OK on success, B_ENTRY_NOT_FOUND if the node has no matching rate,
// or whatever BParameter::SetValue returned.
static status_t
SetRateOnNode(BMediaRoster* r, const media_node& node, int requestedHz,
	const char** outParamName)
{
	BParameterWeb* web = NULL;
	status_t err = r->GetParameterWebFor(node, &web);
	if (err != B_OK || web == NULL)
		return err != B_OK ? err : B_ERROR;
	BDiscreteParameter* rate = FindRateParam(web);
	if (rate == NULL) {
		delete web;
		return B_ENTRY_NOT_FOUND;
	}

	int32 chosen = -1;
	int32 items = rate->CountItems();
	for (int32 i = 0; i < items; i++) {
		int32 val = rate->ItemValueAt(i);
		const char* itemName = rate->ItemNameAt(i);
		// Direct Hz match.
		if (val == requestedHz) {
			chosen = val;
			break;
		}
		// Name match ("48000", "48000 Hz", "48 kHz", ...).
		if (itemName != NULL) {
			int parsed = atoi(itemName);
			if (parsed == requestedHz) {
				chosen = val;
				break;
			}
			if (strstr(itemName, "kHz") != NULL
					&& parsed * 1000 == requestedHz) {
				chosen = val;
				break;
			}
		}
	}
	if (chosen < 0) {
		delete web;
		return B_ENTRY_NOT_FOUND;
	}
	if (outParamName != NULL)
		*outParamName = rate->Name();

	bigtime_t when = system_time();
	err = rate->SetValue(&chosen, sizeof(chosen), when);
	delete web;
	return err;
}


static int
SetRate(BMediaRoster* r, media_node_id dacId, int hz)
{
	int fails = 0;
	int successes = 0;

	// 1) USB DAC node.
	{
		media_node node;
		status_t err = r->GetNodeFor(dacId, &node);
		if (err != B_OK) {
			fprintf(stderr, "renku-usbdac: GetNodeFor(%" B_PRId32 "): %s\n",
				dacId, strerror(err));
			fails++;
		} else {
			const char* paramName = NULL;
			err = SetRateOnNode(r, node, hz, &paramName);
			if (err == B_OK) {
				printf("DAC node %" B_PRId32 " %s <- %d Hz: OK\n",
					dacId, paramName ? paramName : "rate", hz);
				successes++;
			} else if (err == B_ENTRY_NOT_FOUND) {
				fprintf(stderr,
					"DAC node %" B_PRId32 ": %d Hz is not in the allowed "
					"list (try 'rates')\n", dacId, hz);
				fails++;
			} else {
				fprintf(stderr, "DAC node %" B_PRId32 ": SetValue: %s\n",
					dacId, strerror(err));
				fails++;
			}
			r->ReleaseNode(node);
		}
	}

	// 2) System audio mixer. Matching its rate to the DAC avoids a
	//    resample stage inside the mixer -> near bit-perfect path.
	{
		media_node mixer;
		status_t err = r->GetAudioMixer(&mixer);
		if (err != B_OK) {
			fprintf(stderr,
				"renku-usbdac: GetAudioMixer: %s (skipping mixer rate)\n",
				strerror(err));
			fails++;
		} else {
			const char* paramName = NULL;
			err = SetRateOnNode(r, mixer, hz, &paramName);
			if (err == B_OK) {
				printf("system mixer (id=%" B_PRId32 ") %s <- %d Hz: OK\n",
					mixer.node, paramName ? paramName : "rate", hz);
				successes++;
			} else if (err == B_ENTRY_NOT_FOUND) {
				fprintf(stderr,
					"system mixer: %d Hz is not in the allowed list\n", hz);
				fails++;
			} else {
				fprintf(stderr, "system mixer: SetValue: %s\n",
					strerror(err));
				fails++;
			}
			r->ReleaseNode(mixer);
		}
	}

	if (successes == 0)
		return 1;
	if (fails > 0) {
		fprintf(stderr,
			"\nWarning: rate set succeeded for some nodes but not all.\n"
			"The mixer and DAC rates must match for undistorted playback.\n");
		return 1;
	}
	return 0;
}


// Re-assert a node's sample rate in a way that is guaranteed to
// trigger a mixer-connection renegotiation. multi_audio sometimes
// filters SetValue(sameValue) as a no-op, so re-writing the current
// rate alone is unreliable — the clock/format mismatch that causes
// "zipping" distortion on the first plug survives. Bouncing through
// a different supported rate and back forces a parameter-change
// event to propagate.
//
// Falls back to a same-value re-assert (with a short delay) on nodes
// that expose only a single rate (e.g. the SOF internal codec at
// 48 kHz) — those cannot hit the mismatch anyway.
static status_t
BounceRateOnNode(BMediaRoster* r, const media_node& target, int targetHz)
{
	BParameterWeb* web = NULL;
	status_t err = r->GetParameterWebFor(target, &web);
	if (err != B_OK || web == NULL)
		return err != B_OK ? err : B_ERROR;
	BDiscreteParameter* rate = FindRateParam(web);
	if (rate == NULL) {
		delete web;
		return B_ENTRY_NOT_FOUND;
	}

	int32 targetVal = -1;
	int32 otherVal = -1;
	int32 items = rate->CountItems();
	for (int32 i = 0; i < items; i++) {
		int32 val = rate->ItemValueAt(i);
		const char* name = rate->ItemNameAt(i);
		int hz = 0;
		if (name != NULL) {
			int parsed = atoi(name);
			if (strstr(name, "kHz") != NULL)
				parsed *= 1000;
			hz = parsed;
		}
		if (hz == 0 && val >= 8000 && val <= 768000)
			hz = val;
		if (hz == targetHz) {
			targetVal = val;
			break;
		}
	}
	if (targetVal == -1) {
		delete web;
		return B_ENTRY_NOT_FOUND;
	}
	for (int32 i = 0; i < items; i++) {
		int32 val = rate->ItemValueAt(i);
		if (val != targetVal) {
			otherVal = val;
			break;
		}
	}

	bigtime_t when = system_time();
	if (otherVal != -1) {
		rate->SetValue(&otherVal, sizeof(otherVal), when);
		snooze(200 * 1000);
		when = system_time();
	} else {
		snooze(100 * 1000);
	}
	status_t sErr = rate->SetValue(&targetVal, sizeof(targetVal), when);
	delete web;
	return sErr;
}


// Tear down any system-mixer → `targetNodeId` connection. Used when
// switching the default output away from a node that is stale —
// specifically the zombie multi_audio live node left behind by a USB
// DAC hot-unplug. media_server does not reliably disconnect that
// itself, so a naive SetAudioOutput() leaves the mixer wired to a
// dead endpoint: the app keeps producing audio but no sound reaches
// the internal speaker.
static void
DisconnectMixerFromNode(BMediaRoster* r, media_node_id targetNodeId)
{
	if (targetNodeId < 0)
		return;
	media_node mixer;
	if (r->GetAudioMixer(&mixer) != B_OK) {
		printf("[watch]   detach: GetAudioMixer failed\n");
		return;
	}
	media_node target;
	status_t nfErr = r->GetNodeFor(targetNodeId, &target);
	if (nfErr != B_OK) {
		printf("[watch]   detach: GetNodeFor(id=%" B_PRId32 "): %s "
			"(zombie already gone)\n", targetNodeId, strerror(nfErr));
		r->ReleaseNode(mixer);
		return;
	}
	media_input inputs[8];
	int32 count = 0;
	status_t giErr = r->GetConnectedInputsFor(target, inputs, 8, &count);
	if (giErr != B_OK) {
		printf("[watch]   detach: GetConnectedInputsFor(id=%" B_PRId32
			"): %s\n", targetNodeId, strerror(giErr));
	} else {
		printf("[watch]   detach: id=%" B_PRId32 " has %" B_PRId32
			" connected input(s), mixer.port=%" B_PRId32 "\n",
			targetNodeId, count, (int32)mixer.port);
		for (int32 i = 0; i < count; i++) {
			printf("[watch]     input[%" B_PRId32 "] source.port=%"
				B_PRId32 " source.id=%" B_PRId32 "\n",
				i, (int32)inputs[i].source.port, inputs[i].source.id);
			// Only tear down connections whose source is the system
			// mixer. A direct producer→output connection (if any
			// app made one) must be left alone.
			if (inputs[i].source.port != mixer.port) {
				printf("[watch]       -> skip (not mixer)\n");
				continue;
			}
			status_t dErr = r->Disconnect(mixer.node, inputs[i].source,
				target.node, inputs[i].destination);
			printf("[watch]       -> Disconnect: %s\n",
				dErr == B_OK ? "OK" : strerror(dErr));
		}
	}
	r->ReleaseNode(target);
	r->ReleaseNode(mixer);
}


// Returns true once `target` has at least one connected input (i.e.
// the mixer is wired up to it). Polls every 50 ms up to `timeoutUs`.
// False on timeout.
static bool
WaitForMixerConnected(BMediaRoster* r, const media_node& target,
	bigtime_t timeoutUs)
{
	bigtime_t deadline = system_time() + timeoutUs;
	media_input inputs[8];
	for (;;) {
		int32 count = 0;
		if (r->GetConnectedInputsFor(target, inputs, 8, &count) == B_OK
				&& count > 0) {
			return true;
		}
		if (system_time() >= deadline)
			return false;
		snooze(50 * 1000);
	}
}


// Switch default audio output to `target` and force the mixer→output
// connection to renegotiate so clock and format line up.
//
// If `previousNodeId` is given (and differs from `target`), tear
// down the mixer's connection to that previous node first. Critical
// on USB DAC hot-unplug: the previous destination is a zombie
// multi_audio node that media_server does not detach cleanly on its
// own, which leaves the mixer wired to nowhere and the app producing
// into silence.
//
// The rate re-assert must happen AFTER the mixer→output connection
// exists — otherwise the parameter event fires on an idle node and
// the eventual connection carries the original mismatch. So we poll
// for GetConnectedInputsFor and then bounce the rate through a
// different supported value (BounceRateOnNode) to guarantee a real
// parameter change event propagates.
static status_t
SwitchOutputWithReneg(BMediaRoster* r, const media_node& target,
	const char* tag, media_node_id previousNodeId = -1)
{
	printf("[watch] switching to %s (id=%" B_PRId32 ", prev=id=%"
		B_PRId32 ")\n", tag, target.node, previousNodeId);
	if (previousNodeId != -1 && previousNodeId != target.node)
		DisconnectMixerFromNode(r, previousNodeId);

	status_t err = r->SetAudioOutput(target);
	if (err != B_OK) {
		fprintf(stderr, "[watch] SetAudioOutput(%s id=%" B_PRId32 "): %s\n",
			tag, target.node, strerror(err));
		return err;
	}

	bool connected = WaitForMixerConnected(r, target, kWaitForMixerConnectUs);

	int hz = ReadCurrentRateHz(r, target);
	bool bounced = false;
	if (hz > 0 && BounceRateOnNode(r, target, hz) == B_OK)
		bounced = true;

	printf("[watch] -> %s (id=%" B_PRId32 "%s%s%s)\n",
		tag, target.node,
		connected ? "" : ", mixer-connect not seen in time",
		bounced ? ", bounced rate to " : "",
		bounced ? (BString("") << hz << " Hz").String() : "");
	fflush(stdout);
	return B_OK;
}


// Polling watcher: switch to USB DAC when it appears, fall back to an
// internal codec when it disappears. Could be rewritten with
// BMediaRoster::StartWatching + a BLooper for event-driven behavior,
// but polling every couple of seconds is cheap and keeps the binary
// a plain CLI.
//
// State machine:
//   usbPresent is true  -> default output must be the USB DAC node
//   usbPresent is false -> default output must be an internal node
// We track `currentTarget` to avoid re-doing the switch every tick.
static int
Watch()
{
	// Redirect stdout/stderr to a log file so the launch_daemon-managed
	// instance's progress is actually visible (launch_daemon discards
	// stdout). line-buffered so transitions appear promptly.
	const char* kLogPath = "/boot/home/config/var/log/renku-usbdac-watch.log";
	FILE* logfp = freopen(kLogPath, "a", stdout);
	if (logfp != NULL) {
		setvbuf(stdout, NULL, _IOLBF, 0);
		dup2(fileno(stdout), fileno(stderr));
		setvbuf(stderr, NULL, _IOLBF, 0);
	}

	media_node_id currentTarget = -1;
	bool wasUsb = false;

	for (;;) {
		BMediaRoster* r = GetRoster();
		if (r != NULL) {
			media_node usb;
			if (FindUsbNode(r, &usb) == B_OK) {
				if (!wasUsb || usb.node != currentTarget) {
					if (SwitchOutputWithReneg(r, usb, "USB DAC",
							currentTarget) == B_OK) {
						currentTarget = usb.node;
						wasUsb = true;
					}
				}
			} else {
				if (wasUsb || currentTarget == -1) {
					media_node internal;
					if (FindInternalNode(r, &internal) == B_OK) {
						if (internal.node != currentTarget) {
							if (SwitchOutputWithReneg(r, internal,
									"internal speaker",
									currentTarget) == B_OK) {
								currentTarget = internal.node;
								wasUsb = false;
							}
						} else {
							wasUsb = false;
						}
					} else {
						// No internal output is live either. Nothing
						// sensible to do — stay quiet until something
						// shows up.
						wasUsb = false;
					}
				}
			}
		}
		sleep(kWatchPeriodSeconds);
	}
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc < 2)
		return usage(argv[0]);

	const char* cmd = argv[1];

	if (strcmp(cmd, "list") == 0) {
		BMediaRoster* r = GetRoster();
		return r != NULL ? PrintOutputs(r) : 1;
	}
	if (strcmp(cmd, "status") == 0) {
		BMediaRoster* r = GetRoster();
		return r != NULL ? PrintStatus(r) : 1;
	}
	if (strcmp(cmd, "set-usb") == 0) {
		BMediaRoster* r = GetRoster();
		return r != NULL ? SetUsb(r) : 1;
	}
	if (strcmp(cmd, "set") == 0) {
		if (argc < 3)
			return usage(argv[0]);
		char* end = NULL;
		errno = 0;
		long id = strtol(argv[2], &end, 10);
		if (errno != 0 || end == argv[2] || *end != '\0') {
			fprintf(stderr, "renku-usbdac: invalid node id '%s'\n", argv[2]);
			return 2;
		}
		BMediaRoster* r = GetRoster();
		return r != NULL ? SetById(r, (media_node_id)id) : 1;
	}
	if (strcmp(cmd, "watch") == 0)
		return Watch();
	if (strcmp(cmd, "params") == 0) {
		BMediaRoster* r = GetRoster();
		if (r == NULL)
			return 1;
		media_node_id id;
		if (argc >= 3) {
			id = (media_node_id)atol(argv[2]);
		} else {
			media_node usb;
			if (FindUsbNode(r, &usb) != B_OK) {
				fprintf(stderr, "renku-usbdac: no USB DAC and no id given\n");
				return 1;
			}
			id = usb.node;
		}
		return DumpParams(r, id);
	}
	if (strcmp(cmd, "rates") == 0) {
		BMediaRoster* r = GetRoster();
		if (r == NULL)
			return 1;
		media_node_id id;
		if (argc >= 3) {
			id = (media_node_id)atol(argv[2]);
		} else {
			media_node usb;
			if (FindUsbNode(r, &usb) != B_OK) {
				fprintf(stderr, "renku-usbdac: no USB DAC and no id given\n");
				return 1;
			}
			id = usb.node;
		}
		return PrintRates(r, id);
	}
	if (strcmp(cmd, "rate") == 0) {
		if (argc < 3)
			return usage(argv[0]);
		int hz = atoi(argv[2]);
		if (hz <= 0) {
			fprintf(stderr, "renku-usbdac: invalid rate '%s'\n", argv[2]);
			return 2;
		}
		BMediaRoster* r = GetRoster();
		if (r == NULL)
			return 1;
		media_node_id dacId;
		if (argc >= 4) {
			dacId = (media_node_id)atol(argv[3]);
		} else {
			media_node usb;
			if (FindUsbNode(r, &usb) != B_OK) {
				fprintf(stderr,
					"renku-usbdac: no USB DAC found; specify a node id\n");
				return 1;
			}
			dacId = usb.node;
		}
		return SetRate(r, dacId, hz);
	}

	return usage(argv[0]);
}
