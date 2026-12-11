/*
 * Copyright © 2016-2024 Synthstrom Audible Limited
 * Copyright © 2024 Madeline Scyphers
 *
 * This file is part of The Synthstrom Audible Deluge Firmware.
 *
 * The Synthstrom Audible Deluge Firmware is free software: you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software Foundation,
 * either version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with this program.
 * If not, see <https://www.gnu.org/licenses/>.
 */

#include "gui/ui/keyboard/layout/chord_library.h"
#include "gui/colour/colour.h"
#include "gui/colour/palette.h"
#include "gui/ui/audio_recorder.h"
#include "gui/ui/browser/sample_browser.h"
#include "gui/ui/keyboard/chords.h"
#include "gui/ui/keyboard/keyboard_screen.h"
#include "gui/ui/sound_editor.h"
#include "hid/display/display.h"
#include "io/debug/log.h"
#include "model/settings/runtime_feature_settings.h"
#include "model/song/note_spelling.h"
#include "printf.h"
#include "util/functions.h"
#include <cctype>
#include <cmath>
#include <cstring>
#include <stdlib.h>

namespace deluge::gui::ui::keyboard::layout {

/// A chord shape expressed in scale steps from the chord root, so it stays diatonic in any scale
struct DiatonicShape {
	const char* name;
	int8_t degrees[kMaxChordKeyboardSize]; // NONE-terminated
};

// One shape per grid row. The bottom row is the plain triad, stacking further thirds as you go up, with
// three handy non-tertian shapes on top. Constant, so it stays in rodata rather than SDRAM.
const std::array<DiatonicShape, kDisplayHeight> diatonicShapes = {{
    {"TRIAD", {0, 2, 4, NONE, NONE, NONE, NONE}},
    {"7TH", {0, 2, 4, 6, NONE, NONE, NONE}},
    {"9TH", {0, 2, 4, 6, 8, NONE, NONE}},
    {"11TH", {0, 2, 4, 6, 8, 10, NONE}},
    {"13TH", {0, 2, 4, 6, 8, 10, 12}},
    {"6TH", {0, 2, 4, 5, NONE, NONE, NONE}},
    {"SUS4", {0, 3, 4, NONE, NONE, NONE, NONE}},
    {"SHELL", {0, 2, 6, NONE, NONE, NONE, NONE}},
}};

// The jazz library is grouped so each page is one harmonic area. The default library has no such theme,
// so its pages are only ever numbered.
int32_t KeyboardLayoutChordLibrary::noteFromDegreeIndex(int32_t degreeIndex) {
	NoteSet& scaleNotes = getScaleNotes();
	int32_t scaleNoteCount = getScaleNoteCount();
	if (scaleNoteCount <= 0) {
		return getRootNote() + degreeIndex;
	}
	// Floor division, so degrees below the root land an octave down rather than folding back up
	int32_t octave = (int32_t)std::floor((float)degreeIndex / (float)scaleNoteCount);
	int32_t within = degreeIndex - octave * scaleNoteCount;
	return octave * kOctaveSize + getRootNote() + scaleNotes[within];
}

int32_t KeyboardLayoutChordLibrary::degreeIndexFromNote(int32_t note) {
	NoteSet& scaleNotes = getScaleNotes();
	int32_t scaleNoteCount = getScaleNoteCount();
	if (scaleNoteCount <= 0) {
		return note - getRootNote();
	}
	int32_t fromRoot = note - getRootNote();
	int32_t octave = (int32_t)std::floor((float)fromRoot / (float)kOctaveSize);
	int32_t within = fromRoot - octave * kOctaveSize;

	// Land on the highest scale note at or below the requested note, so toggling column modes doesn't jump
	int32_t degree = 0;
	for (int32_t idx = 0; idx < scaleNoteCount; ++idx) {
		if (scaleNotes[idx] <= within) {
			degree = idx;
		}
	}
	return octave * scaleNoteCount + degree;
}

uint8_t KeyboardLayoutChordLibrary::noteFromLeadCoords(int32_t x, int32_t y) {
	// Deliberately the isomorphic layout's own state, so lead mode inherits its scroll and row interval
	KeyboardStateIsomorphic& iso = getState().isomorphic;
	return std::clamp<int32_t>(iso.scrollOffset + x + y * iso.rowInterval, 0, 127);
}

uint8_t KeyboardLayoutChordLibrary::noteFromSplitLeadCoords(int32_t x, int32_t y) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	return std::clamp<int32_t>(state.splitLeadOffset + (x - kSplitLeadFirstColumn) + y * kSplitLeadRowInterval, 0, 127);
}

int32_t KeyboardLayoutChordLibrary::bottomNote() {
	if (usingLeadMode()) {
		return noteFromLeadCoords(0, 0);
	}
	if (usingSplitMode()) {
		return noteFromSplitLeadCoords(kSplitLeadFirstColumn, 0);
	}
	return noteFromCoords(0);
}

void KeyboardLayoutChordLibrary::shiftOctave(int32_t direction) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	if (usingLeadMode()) {
		KeyboardStateIsomorphic& iso = getState().isomorphic;
		iso.scrollOffset = std::clamp<int32_t>(iso.scrollOffset + direction * kOctaveSize, 0, kMaxBottomNote);
	}
	// The chord hand stays put in split mode - its octave is set by the key - so the pads move the solo hand
	else if (usingSplitMode()) {
		state.splitLeadOffset = std::clamp<int32_t>(state.splitLeadOffset + direction * kOctaveSize, 0, kMaxBottomNote);
	}
	else if (usingScaleDegrees()) {
		// An octave is a whole scale's worth of steps, however many notes that scale has
		int32_t scaleNoteCount = std::max<int32_t>(1, getScaleNoteCount());
		state.degreeOffset =
		    std::clamp<int32_t>(state.degreeOffset + direction * scaleNoteCount, 0, scaleNoteCount * 8);
	}
	else {
		state.noteOffset = std::clamp<int32_t>(state.noteOffset + direction * kOctaveSize, 0, kMaxBottomNote);
	}
}

uint8_t KeyboardLayoutChordLibrary::noteFromCoords(int32_t x) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	if (usingScaleDegrees()) {
		return noteFromDegreeIndex(state.degreeOffset + x);
	}
	return state.noteOffset + x;
}

int32_t KeyboardLayoutChordLibrary::buildDiatonicChord(int32_t x, int32_t shapeNo,
                                                       int32_t notes[kMaxChordKeyboardSize]) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	// Diatonic mode always counts in scale steps, whether or not the columns are showing scale degrees
	int32_t rootDegree = usingScaleDegrees() ? state.degreeOffset + x : degreeIndexFromNote(state.noteOffset + x);

	const DiatonicShape& shape = diatonicShapes[shapeNo];
	int32_t count = 0;
	for (int32_t i = 0; i < kMaxChordKeyboardSize; ++i) {
		if (shape.degrees[i] == NONE) {
			break;
		}
		notes[count++] = noteFromDegreeIndex(rootDegree + shape.degrees[i]);
	}
	return count;
}

const char* KeyboardLayoutChordLibrary::nameForIntervals(NoteSet intervals) {
	// Search the built-in set and the active library - a file may name chords the default set has no symbol
	// for and vice versa, and here we only want the label
	for (const Chord& chord : defaultChordLibrary) {
		if (chord.intervalSet.toBits() == intervals.toBits() && *chord.name) {
			return chord.name;
		}
	}
	for (int8_t i = 0; i < chordLibrary.chordCount(); i++) {
		const Chord& chord = chordLibrary.chord(i);
		if (chord.intervalSet.toBits() == intervals.toBits() && *chord.name) {
			return chord.name;
		}
	}
	return nullptr;
}

int32_t KeyboardLayoutChordLibrary::currentPage() {
	int32_t page = getState().chordLibrary.chordList.chordRowOffset / kDisplayHeight;
	// An empty library has no pages at all, so clamp to the first one rather than to -1
	return std::clamp<int32_t>(page, 0, std::max<int32_t>(0, pageCount() - 1));
}

int32_t KeyboardLayoutChordLibrary::pageCount() {
	int32_t count = getState().chordLibrary.chordList.chordCount();
	return std::min<int32_t>(kVerticalPages, (count + kDisplayHeight - 1) / kDisplayHeight);
}

void KeyboardLayoutChordLibrary::evaluatePads(PressedPad presses[kMaxNumKeyboardPadPresses]) {
	currentNotesState = NotesState{}; // Erase active notes
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	int8_t heldX = -1;
	int8_t heldY = -1;

	// We run through the presses in reverse order to display the most recent pressed chord on top
	for (int32_t idxPress = kMaxNumKeyboardPadPresses - 1; idxPress >= 0; --idxPress) {

		PressedPad pressed = presses[idxPress];

		if (pressed.x == kControlColumn) {
			if (pressed.active) {
				// Holding a control pad names it, so it can be identified without committing to it
				heldX = pressed.x;
				heldY = pressed.y;
			}
			// Act on the release, which is delivered exactly once. evaluatePads() replays every held pad on
			// each pad and encoder event, so a toggle driven from the press would fire over and over.
			else if (!pressed.dead) {
				handleControlPad(pressed.x, pressed.y);
			}
			continue;
		}

		if (!pressed.active || pressed.x >= kChordLibraryColumns) {
			continue;
		}

		if (usingLeadMode()) {
			uint8_t note = noteFromLeadCoords(pressed.x, pressed.y);
			drawChordName(note);
			enableNote(note, velocityFor(pressed));
			continue;
		}

		if (isSplitLeadColumn(pressed.x)) {
			uint8_t note = noteFromSplitLeadCoords(pressed.x, pressed.y);
			drawChordName(note);
			enableNote(note, velocityFor(pressed));
			continue;
		}
		if (!isChordColumn(pressed.x)) {
			continue; // The divider between the two hands
		}

		if (usingDiatonicQuality()) {
			int32_t notes[kMaxChordKeyboardSize];
			int32_t count = buildDiatonicChord(pressed.x, pressed.y, notes);
			if (count == 0) {
				continue;
			}

			// Name the chord by matching what we built against the libraries; not every diatonic stack has a
			// symbol in them, so fall back to naming the shape instead
			NoteSet intervals;
			for (int32_t i = 0; i < count; ++i) {
				intervals.add((notes[i] - notes[0]) % kOctaveSize);
			}
			const char* name = nameForIntervals(intervals);
			drawChordName(notes[0], name ? name : "", name ? "" : diatonicShapes[pressed.y].name);

			for (int32_t i = 0; i < count; ++i) {
				enableNote(notes[i], velocityFor(pressed));
			}
			continue;
		}

		int32_t chordNo = getChordNo(pressed.y);

		Voicing voicing = state.chordList.getChordVoicing(chordNo);
		drawChordName(noteFromCoords(pressed.x), state.chordList.chord(chordNo).name, voicing.supplementalName);

		for (int i = 0; i < kMaxChordKeyboardSize; i++) {
			int32_t offset = voicing.offsets[i];
			if (offset == NONE) {
				continue;
			}
			enableNote(noteFromCoords(pressed.x) + offset, velocityFor(pressed));
		}
	}

	// Only on the way down - a release has already put its own confirmation on the display
	if (heldX != lastDescribedX || heldY != lastDescribedY) {
		lastDescribedX = heldX;
		lastDescribedY = heldY;
		if (heldX >= 0) {
			popupControlState(heldX, heldY);
		}
	}

	ColumnControlsKeyboard::evaluatePads(presses);
}

void KeyboardLayoutChordLibrary::popupPage(int32_t page) {
	char shortText[8];
	char longText[32];
	sprintf(shortText, "PG%d", (int)page + 1);

	const char* label = chordLibrary.pageName(page);
	if (label) {
		sprintf(longText, "Page %d - %s", (int)page + 1, label);
	}
	else {
		sprintf(longText, "Page %d", (int)page + 1);
	}

	char const* shortLong[2] = {shortText, longText};
	display->displayPopup(shortLong);
}

void KeyboardLayoutChordLibrary::popupLibraryName() {
	const char* name = chordLibrary.name();
	char shortText[5];
	for (int32_t i = 0; i < 4; i++) {
		shortText[i] = name[i] ? toupper(name[i]) : '\0';
		if (!name[i]) {
			break;
		}
	}
	shortText[4] = '\0';
	char longText[80];
	if (chordLibrary.lastError() != nullptr) {
		// The file could not be used, so say why rather than pretend it is playing
		snprintf(longText, sizeof(longText), "%s: %s", name, chordLibrary.lastError());
		strcpy(shortText, "ERR");
	}
	else {
		snprintf(longText, sizeof(longText), "Set: %s", name);
	}
	char const* shortLong[2] = {shortText, longText};
	display->displayPopup(shortLong);
}

void KeyboardLayoutChordLibrary::popupOctave() {
	char noteName[8] = {0};
	char longText[32];
	noteCodeToString(bottomNote(), noteName, nullptr, true, useSharpsForNoteNames());
	// Naming this "Octave" invited reading it as the key, which it is not - it is where the grid starts
	sprintf(longText, "Bottom left: %s", noteName);

	char const* shortLong[2] = {noteName, longText};
	display->displayPopup(shortLong);
}

void KeyboardLayoutChordLibrary::popupControlState(int32_t x, int32_t y) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	if (!controlPadActive(x, y)) {
		return;
	}
	if (y == kControlRowPage) {
		if (usingDiatonicQuality()) {
			char const* text[2] = {"DIAT", "Diatonic: no pages"};
			display->displayPopup(text);
		}
		else {
			popupPage(currentPage());
		}
		return;
	}

	if (y == kControlRowLead || y == kControlRowSplit) {
		char const* lead[2] = {"LEAD", "Playing: lead"};
		char const* split[2] = {"SPLT", "Playing: chords + 4ths"};
		char const* chords[2] = {"CHRD", "Playing: chords"};
		display->displayPopup(state.leadMode ? lead : usingSplitMode() ? split : chords);
		return;
	}

	if (y == kControlRowOctaveDown || y == kControlRowOctaveUp) {
		popupOctave();
		return;
	}

	if (y == kControlRowScaleDegree || y == kControlRowDiatonic) {
		if (!scaleModesActive()) {
			char const* text[2] = {"SCAL", "Needs scale mode"};
			display->displayPopup(text);
			return;
		}
		if (y == kControlRowScaleDegree) {
			if (usingSplitMode()) {
				char const* text[2] = {"DEGR", "Split: always scale degree"};
				display->displayPopup(text);
				return;
			}
			char const* on[2] = {"DEGR", "Columns: scale degree"};
			char const* off[2] = {"CHRM", "Columns: chromatic"};
			display->displayPopup(state.scaleDegreeColumns ? on : off);
		}
		else {
			char const* on[2] = {"DIAT", "Rows: diatonic"};
			char const* off[2] = {"LIB", "Rows: chord library"};
			display->displayPopup(state.diatonicQuality ? on : off);
		}
		return;
	}

	if (y == kControlRowLibrary) {
		popupLibraryName();
	}
}

bool KeyboardLayoutChordLibrary::controlPadActive(int32_t x, int32_t y) {
	if (x != kControlColumn) {
		return false; // The buffer column beside the strip never does anything
	}
	// Pages and the chord-grid modes mean nothing while playing single notes, so they are dark and inert in
	// lead mode - only the octave pads and the way back out stay live
	if (usingLeadMode()) {
		return y < kControlRowScaleDegree && y != kControlRowPage;
	}
	return true;
}

void KeyboardLayoutChordLibrary::setSplitMode(bool on) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	if (state.splitMode == on) {
		return;
	}
	// Split mode forces scale-degree columns. If the plain grid is chromatic, hand the scroll position across
	// so the first column stays on (or just below) the same note either way.
	if (scaleModesActive() && !state.scaleDegreeColumns) {
		if (on) {
			state.degreeOffset = degreeIndexFromNote(state.noteOffset);
		}
		else {
			state.noteOffset = noteFromDegreeIndex(state.degreeOffset);
		}
	}
	state.splitMode = on;
}

void KeyboardLayoutChordLibrary::handleControlPad(int32_t x, int32_t y) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	if (!controlPadActive(x, y)) {
		return;
	}
	if (y == kControlRowPage) {
		// Diatonic mode has one fixed screen of shapes, so there are no pages to step through
		int32_t pages = pageCount();
		if (!usingDiatonicQuality() && pages > 1) {
			int32_t page = (currentPage() + 1) % pages;
			int32_t maxRowOffset = std::max<int32_t>(0, state.chordList.chordCount() - kDisplayHeight);
			state.chordList.chordRowOffset = std::min<int32_t>(page * kDisplayHeight, maxRowOffset);
		}
	}
	else if (y == kControlRowLead) {
		state.leadMode = !state.leadMode;
		if (state.leadMode) {
			setSplitMode(false);
		}
	}
	else if (y == kControlRowSplit) {
		setSplitMode(!state.splitMode);
		state.leadMode = false;
	}
	else if (y == kControlRowOctaveDown) {
		shiftOctave(-1);
	}
	else if (y == kControlRowOctaveUp) {
		shiftOctave(1);
	}
	else if (y == kControlRowScaleDegree) {
		if (scaleModesActive() && !usingSplitMode()) {
			// Keep both column modes pointing at roughly the same note so toggling doesn't jump the keyboard
			if (state.scaleDegreeColumns) {
				state.noteOffset = noteFromDegreeIndex(state.degreeOffset);
			}
			else {
				state.degreeOffset = degreeIndexFromNote(state.noteOffset);
			}
			state.scaleDegreeColumns = !state.scaleDegreeColumns;
		}
	}
	else if (y == kControlRowDiatonic) {
		if (scaleModesActive()) {
			state.diatonicQuality = !state.diatonicQuality;
		}
	}
	else if (y == kControlRowLibrary) {
		// Steps Default -> each file in CHORDS/ -> Default. The choice is a global setting rather than
		// per-clip state, and reaches the card on the next settings write, like a change made from the menu.
		chordLibrary.selectNext();
		state.chordList.refreshFromSettings();
	}

	// Same report either way: held it describes the pad, released it confirms what the pad just did
	popupControlState(x, y);
	precalculate();
	keyboardScreen.requestRendering();
}

void KeyboardLayoutChordLibrary::handleVerticalEncoder(int32_t offset) {
	if (verticalEncoderHandledByColumns(offset)) {
		return;
	}
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	if (usingLeadMode()) {
		KeyboardStateIsomorphic& iso = getState().isomorphic;
		iso.scrollOffset = std::clamp<int32_t>(iso.scrollOffset + offset * iso.rowInterval, 0, kMaxBottomNote);
		precalculate();
		return;
	}

	// Diatonic mode shows one fixed screen of shapes, so there is nothing to scroll through
	if (usingDiatonicQuality()) {
		return;
	}

	state.chordList.adjustChordRowOffset(offset);
	precalculate();
}

void KeyboardLayoutChordLibrary::handleHorizontalEncoder(int32_t offset, bool shiftEnabled,
                                                         PressedPad presses[kMaxNumKeyboardPadPresses],
                                                         bool encoderPressed) {
	if (horizontalEncoderHandledByColumns(offset, shiftEnabled)) {
		return;
	}
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	if (encoderPressed) {
		for (int32_t idxPress = kMaxNumKeyboardPadPresses - 1; idxPress >= 0; --idxPress) {

			PressedPad pressed = presses[idxPress];
			if (pressed.active && isChordColumn(pressed.x)) {

				int32_t chordNo = getChordNo(pressed.y);

				state.chordList.adjustVoicingOffset(chordNo, offset);
			}
		}
	}
	else if (usingLeadMode()) {
		KeyboardStateIsomorphic& iso = getState().isomorphic;
		iso.scrollOffset = std::clamp<int32_t>(iso.scrollOffset + offset, 0, kMaxBottomNote);
	}
	else if (usingScaleDegrees()) {
		state.degreeOffset += offset;
	}
	else {
		state.noteOffset += offset;
	}
	precalculate();
}

void KeyboardLayoutChordLibrary::precalculate() {
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	// The chord set is a community feature setting, which can be changed while a clip already holds a ChordList.
	// This also makes sure the shared chord table is loaded at all; it is a no-op once nothing has changed.
	state.chordList.refreshFromSettings();

	// Line the grid up with the song's key. This can't be done in the constructor, because at constructor
	// time root note changes from the default menu or the song aren't visible yet.
	int32_t rootNote = getRootNote();
	if (state.appliedRootNote < 0) {
		state.noteOffset += rootNote;
		state.splitLeadOffset += rootNote;
	}
	else if (state.appliedRootNote != rootNote) {
		// Follow later key changes too. Without this the grid stays stranded on the old tonic, so changing
		// the key to A leaves the first column on C and anything reporting that column names the wrong note.
		state.noteOffset += rootNote - state.appliedRootNote;
		state.splitLeadOffset += rootNote - state.appliedRootNote;
	}
	state.appliedRootNote = rootNote;
	state.noteOffset = std::clamp<int32_t>(state.noteOffset, 0, kMaxBottomNote);
	state.splitLeadOffset = std::clamp<int32_t>(state.splitLeadOffset, 0, kMaxBottomNote);

	uint8_t hueStepSize = 192 / (kVerticalPages - 1); // 192 is the hue range for the rainbow
	for (int32_t i = 0; i < pageColours.size(); ++i) {
		pageColours[i] = getNoteColour(i * hueStepSize);
	}
}

void KeyboardLayoutChordLibrary::renderPads(RGB image[][kDisplayWidth + kSideBarWidth]) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;
	bool inScaleMode = getScaleModeEnabled();

	// Precreate list of all scale notes per octave
	NoteSet octaveScaleNotes;
	if (inScaleMode) {
		NoteSet& scaleNotes = getScaleNotes();
		for (uint8_t idx = 0; idx < getScaleNoteCount(); ++idx) {
			octaveScaleNotes.add(scaleNotes[idx]);
		}
	}

	bool diatonic = usingDiatonicQuality();

	// Lead mode replaces the chord grid with single notes, but keeps the control strips so there is a way back
	if (usingLeadMode()) {
		for (int32_t x = 0; x < kChordLibraryColumns; x++) {
			for (int32_t y = 0; y < kDisplayHeight; ++y) {
				int32_t noteCode = noteFromLeadCoords(x, y);
				uint16_t noteWithinOctave = (uint16_t)((noteCode + kOctaveSize) - getRootNote()) % kOctaveSize;
				RGB colour = getNoteColour((noteCode % state.rowInterval) * state.rowColorMultiplier);

				if (noteWithinOctave == 0) {
					image[y][x] = colour;
				}
				else if (!inScaleMode || octaveScaleNotes.has(noteWithinOctave)) {
					image[y][x] = colour.dim(2);
				}
				else {
					image[y][x] = colour.dim(5);
				}
			}
		}
		renderControlColumn(image);
		return;
	}

	bool split = usingSplitMode();
	int32_t chordColumns = split ? kSplitChordColumns : kChordLibraryColumns;

	// Iterate over grid image
	for (int32_t x = 0; x < chordColumns; x++) {
		int32_t noteCode = noteFromCoords(x);
		uint16_t noteWithinOctave = (uint16_t)((noteCode + kOctaveSize) - getRootNote()) % kOctaveSize;
		RGB columnColour = getNoteColour((noteCode % state.rowInterval) * state.rowColorMultiplier);
		bool rootInScale = inScaleMode && octaveScaleNotes.has(noteWithinOctave);

		for (int32_t y = 0; y < kDisplayHeight; ++y) {
			int32_t chordNo = getChordNo(y);

			// Diatonic shapes are built out of the scale, so every pad is playable and only the root
			// note needs picking out
			if (diatonic) {
				image[y][x] = (noteWithinOctave == 0) ? columnColour : columnColour.dim(1);
			}
			else if (inScaleMode) {
				NoteSet intervalSet = state.chordList.chord(chordNo).intervalSet;
				NoteSet modulatedNoteSet = intervalSet.modulateByOffset(noteWithinOctave);

				if (modulatedNoteSet.isSubsetOf(octaveScaleNotes)) {
					image[y][x] = columnColour;
				}
				// Chromatic columns include roots that are not in the key at all. Separating those from roots
				// that are in the key but carry an extension that isn't keeps a usable column from looking
				// identical to one that can never be played in key.
				else if (rootInScale) {
					image[y][x] = columnColour.dim(2);
				}
				else {
					image[y][x] = columnColour.dim(5);
				}
			}
			// Outside scale mode nothing can be checked against a scale, so just highlight the root note
			else if (noteWithinOctave == 0) {
				image[y][x] = columnColour;
			}
			else {
				image[y][x] = columnColour.dim(4);
			}
		}
	}

	if (split) {
		// Dark divider, then the fourths grid coloured like the lead grid: root bright, scale notes lit,
		// everything else faint
		for (int32_t y = 0; y < kDisplayHeight; ++y) {
			image[y][kSplitDividerColumn] = colours::black;
		}
		for (int32_t x = kSplitLeadFirstColumn; x < kChordLibraryColumns; x++) {
			for (int32_t y = 0; y < kDisplayHeight; ++y) {
				int32_t noteCode = noteFromSplitLeadCoords(x, y);
				uint16_t noteWithinOctave = (uint16_t)((noteCode + kOctaveSize) - getRootNote()) % kOctaveSize;
				RGB colour = getNoteColour((noteCode % state.rowInterval) * state.rowColorMultiplier);

				if (noteWithinOctave == 0) {
					image[y][x] = colour;
				}
				else if (!inScaleMode || octaveScaleNotes.has(noteWithinOctave)) {
					image[y][x] = colour.dim(2);
				}
				else {
					image[y][x] = colour.dim(5);
				}
			}
		}
	}

	renderControlColumn(image);
}

void KeyboardLayoutChordLibrary::renderControlColumn(RGB image[][kDisplayWidth + kSideBarWidth]) {
	KeyboardStateChordLibrary& state = getState().chordLibrary;

	bool diatonic = usingDiatonicQuality();
	bool lead = usingLeadMode();
	int32_t pages = pageCount();

	// The buffer column stays dark, so the strip reads as one column with room to miss beside it
	for (int32_t y = 0; y < kDisplayHeight; ++y) {
		image[y][kControlBufferColumn] = colours::black;
	}

	// Blank the whole control column first, so the gap between the mode and play groups stays clean
	for (int32_t y = 0; y < kDisplayHeight; ++y) {
		image[y][kControlColumn] = colours::black;
	}

	// The scale-aware modes have nothing to work from without a scale, so show them as inert
	bool scaleAvailable = scaleModesActive();
	auto toggleColour = [scaleAvailable](RGB colour, bool on) {
		if (!scaleAvailable) {
			return colours::grey;
		}
		return on ? colour : colour.forTail();
	};

	if (!lead) {
		// One pad steps through the library's pages, wearing the colour of the page it is showing
		if (diatonic) {
			image[kControlRowPage][kControlColumn] = colours::grey;
		}
		else {
			RGB pageColour = pageColours[currentPage()];
			image[kControlRowPage][kControlColumn] = (pages > 1) ? pageColour : pageColour.forTail();
		}

		// Split mode fixes the columns to scale degrees, so the toggle shows as on but inert
		image[kControlRowScaleDegree][kControlColumn] =
		    usingSplitMode() ? colours::grey : toggleColour(colours::darkblue, state.scaleDegreeColumns);
		image[kControlRowDiatonic][kControlColumn] = toggleColour(colours::green, state.diatonicQuality);

		// The built-in set is dim, a library from the card is bright
		image[kControlRowLibrary][kControlColumn] =
		    (chordLibrary.library() == ChordLibraryType::FILE) ? colours::yellow : colours::orange.forTail();
	}

	// Play group: brighter cyan is up, so the pair reads as a direction without a label
	image[kControlRowOctaveUp][kControlColumn] = colours::cyan_full;
	image[kControlRowOctaveDown][kControlColumn] = colours::cyan;
	image[kControlRowLead][kControlColumn] = state.leadMode ? colours::pink : colours::pink.forTail();
	image[kControlRowSplit][kControlColumn] = usingSplitMode() ? colours::purple : colours::purple.forTail();
}

void KeyboardLayoutChordLibrary::drawChordName(int16_t noteCode, const char* chordName, const char* voicingName) {
	char noteName[3] = {0};
	int32_t isNatural = 1; // gets modified inside noteCodeToString to be 0 if sharp.
	noteCodeToString(noteCode, noteName, &isNatural, false, useSharpsForNoteNames());

	char fullChordName[300];

	if (voicingName && *voicingName) {
		sprintf(fullChordName, "%s%s - %s", noteName, chordName, voicingName);
	}
	else {
		sprintf(fullChordName, "%s%s", noteName, chordName);
	}

	if (display->haveOLED()) {
		display->popupTextTemporary(fullChordName);
	}
	else {
		int8_t drawDot = !isNatural ? 0 : 255;
		display->setScrollingText(fullChordName, 0);
	}
}

bool KeyboardLayoutChordLibrary::allowSidebarType(ColumnControlFunction sidebarType) {
	if ((sidebarType == ColumnControlFunction::CHORD)) {
		return false;
	}
	return true;
}

} // namespace deluge::gui::ui::keyboard::layout
