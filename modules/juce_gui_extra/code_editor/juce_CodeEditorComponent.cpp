/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-8-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

namespace juce
{

//==============================================================================
class CodeEditorComponent::CodeEditorAccessibilityHandler final : public AccessibilityHandler
{
public:
    explicit CodeEditorAccessibilityHandler (CodeEditorComponent& codeEditorComponentToWrap)
        : AccessibilityHandler (codeEditorComponentToWrap,
                                codeEditorComponentToWrap.isReadOnly() ? AccessibilityRole::staticText
                                                                       : AccessibilityRole::editableText,
                                {},
                                { std::make_unique<CodeEditorComponentTextInterface> (codeEditorComponentToWrap) })
    {
    }

private:
    class CodeEditorComponentTextInterface final : public AccessibilityTextInterface
    {
    public:
        explicit CodeEditorComponentTextInterface (CodeEditorComponent& codeEditorComponentToWrap)
            : codeEditorComponent (codeEditorComponentToWrap)
        {
        }

        bool isDisplayingProtectedText() const override
        {
            return false;
        }

        bool isReadOnly() const override
        {
            return codeEditorComponent.isReadOnly();
        }

        int getTotalNumCharacters() const override
        {
            return codeEditorComponent.document.getAllContent().length();
        }

        Range<int> getSelection() const override
        {
            return { codeEditorComponent.selectionStart.getPosition(),
                     codeEditorComponent.selectionEnd.getPosition() };
        }

        void setSelection (Range<int> r) override
        {
            codeEditorComponent.setHighlightedRegion (r);
        }

        String getText (Range<int> r) const override
        {
            auto& doc = codeEditorComponent.document;

            return doc.getTextBetween (CodeDocument::Position (doc, r.getStart()),
                                       CodeDocument::Position (doc, r.getEnd()));
        }

        void setText (const String& newText) override
        {
            codeEditorComponent.document.replaceAllContent (newText);
        }

        int getTextInsertionOffset() const override
        {
            return codeEditorComponent.caretPos.getPosition();
        }

        RectangleList<int> getTextBounds (Range<int> textRange) const override
        {
            const auto localRects = codeEditorComponent.getTextBounds (textRange);

            RectangleList<int> globalRects;

            for (auto r : localRects)
                globalRects.add (codeEditorComponent.localAreaToGlobal (r));

            return globalRects;
        }

        int getOffsetAtPoint (Point<int> point) const override
        {
            return codeEditorComponent.getPositionAt (point.x, point.y).getPosition();
        }

    private:
        CodeEditorComponent& codeEditorComponent;
    };

    //==============================================================================
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CodeEditorAccessibilityHandler)
};

//==============================================================================
class CodeEditorComponent::CodeEditorLine
{
public:
    CodeEditorLine() noexcept {}

    struct WrapSegment
    {
        int columnStart;  // inclusive, post-tab-expansion
        int columnEnd;    // exclusive

        bool operator== (const WrapSegment& other) const noexcept
        {
            return columnStart == other.columnStart && columnEnd == other.columnEnd;
        }
    };

    // Atom range pre-translated from char-space (where the public API stores it)
    // into raw column-space (post-tab-expansion), cached here so paint-time
    // helpers don't have to walk the line text repeatedly.
    struct AtomicColumnRange
    {
        int rawColumnStart;        // inclusive, raw post-tab column
        int rawColumnEnd;          // exclusive, raw post-tab column
        int displayWidthColumns;   // visual width

        bool operator== (const AtomicColumnRange& o) const noexcept
        {
            return rawColumnStart == o.rawColumnStart
                && rawColumnEnd == o.rawColumnEnd
                && displayWidthColumns == o.displayWidthColumns;
        }
    };

    bool update (CodeDocument& codeDoc, int lineNum,
                 CodeDocument::Iterator& source,
                 CodeTokeniser* tokeniser, const int tabSpaces,
                 const CodeDocument::Position& selStart,
                 const CodeDocument::Position& selEnd,
                 int wrapColumnsAvailable,
                 const Array<CodeEditorComponent::AtomicGlyphRun>* lineRuns = nullptr)
    {
        Array<SyntaxToken> newTokens;
        newTokens.ensureStorageAllocated (8);

        if (tokeniser == nullptr)
        {
            auto line = codeDoc.getLine (lineNum);
            addToken (newTokens, line, line.length(), -1);
        }
        else if (lineNum < codeDoc.getNumLines())
        {
            const CodeDocument::Position pos (codeDoc, lineNum, 0);
            createTokens (pos.getPosition(), pos.getLineText(),
                          source, *tokeniser, newTokens);
        }

        replaceTabsWithSpaces (newTokens, tabSpaces);

        // Translate atomic runs from char-space → raw column-space (uses line
        // text + tab settings to walk through the same column math the editor
        // applies). Cached for use by computeWrapSegments and getHighlightArea.
        Array<AtomicColumnRange> newAtomColRanges;
        if (lineRuns != nullptr && ! lineRuns->isEmpty())
        {
            auto lineText = codeDoc.getLine (lineNum);
            for (const auto& r : *lineRuns)
            {
                AtomicColumnRange acr;
                acr.rawColumnStart      = indexToColumn (r.charStartInLine, lineText, tabSpaces);
                acr.rawColumnEnd        = indexToColumn (r.charEndInLine,   lineText, tabSpaces);
                acr.displayWidthColumns = r.displayWidthColumns;
                newAtomColRanges.add (acr);
            }
        }

        int newHighlightStart = 0;
        int newHighlightEnd = 0;

        if (selStart.getLineNumber() <= lineNum && selEnd.getLineNumber() >= lineNum)
        {
            auto line = codeDoc.getLine (lineNum);

            CodeDocument::Position lineStart (codeDoc, lineNum, 0), lineEnd (codeDoc, lineNum + 1, 0);
            // Compute highlight columns in DRAWN column-space (atoms expand to
            // displayWidthColumns) so getHighlightArea draws a rectangle that
            // visually covers the atom — including the gap pixels under the widget.
            newHighlightStart = indexToColumnAtomic (jmax (0, selStart.getPosition() - lineStart.getPosition()),
                                                     line, tabSpaces, lineRuns);
            newHighlightEnd = indexToColumnAtomic (jmin (lineEnd.getPosition() - lineStart.getPosition(), selEnd.getPosition() - lineStart.getPosition()),
                                                   line, tabSpaces, lineRuns);
        }

        Array<WrapSegment> newSegments;
        computeWrapSegments (newTokens, wrapColumnsAvailable, newAtomColRanges, newSegments);

        bool segmentsChanged = (newSegments != wrapSegments);
        bool atomRangesChanged = (newAtomColRanges != atomColumnRanges);

        if (newHighlightStart != highlightColumnStart || newHighlightEnd != highlightColumnEnd)
        {
            highlightColumnStart = newHighlightStart;
            highlightColumnEnd = newHighlightEnd;
        }
        else if (tokens == newTokens && ! segmentsChanged && ! atomRangesChanged)
        {
            return false;
        }

        tokens.swapWith (newTokens);
        wrapSegments.swapWith (newSegments);
        atomColumnRanges.swapWith (newAtomColRanges);
        return true;
    }

    int getNumWrapRows() const noexcept
    {
        return jmax (1, wrapSegments.size());
    }

    int getWrapRowForColumn (int column) const noexcept
    {
        for (int i = wrapSegments.size(); --i >= 0;)
            if (column >= wrapSegments.getReference (i).columnStart)
                return i;

        return 0;
    }

    int getColumnStartForRow (int row) const noexcept
    {
        if (wrapSegments.isEmpty()) return 0;
        return wrapSegments.getReference (jlimit (0, wrapSegments.size() - 1, row)).columnStart;
    }

    int getColumnEndForRow (int row) const noexcept
    {
        if (wrapSegments.isEmpty()) return 0;
        return wrapSegments.getReference (jlimit (0, wrapSegments.size() - 1, row)).columnEnd;
    }

    RectangleList<float> getHighlightArea (float x, int y, int lineH, float characterWidth) const
    {
        return getHighlightArea (x, y, lineH, characterWidth, { highlightColumnStart, highlightColumnEnd });
    }

    RectangleList<float> getHighlightArea (float x,
                                           int y,
                                           int lineH,
                                           float characterWidth,
                                           Range<int> highlightColumns) const
    {
        RectangleList<float> result;

        if (highlightColumns.isEmpty())
            return result;

        const int numRows = getNumWrapRows();

        for (int row = 0; row < numRows; ++row)
        {
            const int rowStart = wrapSegments.isEmpty() ? 0 : wrapSegments.getReference (row).columnStart;
            const int rowEnd   = wrapSegments.isEmpty() ? std::numeric_limits<int>::max()
                                                        : wrapSegments.getReference (row).columnEnd;

            const int hStart = jmax (highlightColumns.getStart(), rowStart);
            const int hEnd   = jmin (highlightColumns.getEnd(),   rowEnd);

            if (hEnd <= hStart) continue;

            const float rowY = (float) y + (float) row * (float) lineH;
            const float startX = x + (float) (hStart - rowStart) * characterWidth - 1.0f;
            const float widthPx = (float) (hEnd - hStart) * characterWidth + 1.5f;

            result.add ({ startX, rowY - 0.5f, widthPx, (float) lineH + 1.0f });
        }

        return result;
    }

    // Append a slice [absStart, absEnd) of source text to `as` while applying
    // atomic-run rewrites: chars inside an atom are skipped, and at atom-start
    // displayWidthColumns spaces are inserted instead. Spaces are invisible in
    // a monospace editor but advance the visible column count by exactly the
    // expected amount, so subsequent text aligns correctly past the atom.
    //
    // `nextRunIdx` is in/out — caller starts at 0 and the helper advances it
    // as runs are consumed; calling for a later token preserves position.
    // Returns the number of *visible columns* advanced (raw chars on non-atom
    // text; displayWidthColumns when crossing an atom).
    static int appendSliceWithAtomicRewrite (AttributedString& as,
                                              const String& tokenText,
                                              int tokenStartChar,
                                              int sliceStartInToken,
                                              int sliceEndInToken,
                                              const Font& fontToUse,
                                              Colour colour,
                                              const Array<CodeEditorComponent::AtomicGlyphRun>* runs,
                                              int& nextRunIdx)
    {
        int columnsAdvanced = 0;
        int posInToken = sliceStartInToken;
        int sliceCursor = sliceStartInToken;

        while (posInToken < sliceEndInToken)
        {
            const int absChar = tokenStartChar + posInToken;

            if (runs != nullptr)
            {
                // Discard runs we've already passed (e.g. atom landed in a prior token).
                while (nextRunIdx < runs->size()
                        && runs->getReference (nextRunIdx).charEndInLine <= absChar)
                    ++nextRunIdx;

                if (nextRunIdx < runs->size())
                {
                    const auto& run = runs->getReference (nextRunIdx);

                    // Inside an atom that started before this slice — skip char silently.
                    if (absChar >= run.charStartInLine && absChar < run.charEndInLine)
                    {
                        sliceCursor = posInToken + 1;
                        ++posInToken;
                        continue;
                    }

                    // At atom start — flush prefix slice, emit padding spaces.
                    if (absChar == run.charStartInLine)
                    {
                        if (posInToken > sliceCursor)
                        {
                            as.append (tokenText.substring (sliceCursor, posInToken),
                                       fontToUse, colour);
                            columnsAdvanced += (posInToken - sliceCursor);
                        }

                        as.append (String::repeatedString (" ", run.displayWidthColumns),
                                   fontToUse, colour);
                        columnsAdvanced += run.displayWidthColumns;

                        // Skip ALL atom chars in this token (the previous bug
                        // only skipped one — multi-char literals leaked their
                        // trailing chars into the AS as visible text past the
                        // widget gap). Cross-token atoms: if charsToSkipInToken
                        // < rawCharsInRun, leave nextRunIdx pointing at this
                        // run so the next token's "Inside an atom" branch can
                        // continue skipping.
                        const int rawCharsInRun = run.charEndInLine - run.charStartInLine;
                        const int absSliceLimit = tokenStartChar + sliceEndInToken;
                        const int charsToSkipInToken = juce::jmin (rawCharsInRun,
                                                                    absSliceLimit - absChar);
                        posInToken += charsToSkipInToken;
                        sliceCursor = posInToken;
                        if (charsToSkipInToken == rawCharsInRun)
                            ++nextRunIdx;
                        continue;
                    }
                }
            }

            ++posInToken;
        }

        if (posInToken > sliceCursor)
        {
            as.append (tokenText.substring (sliceCursor, posInToken),
                       fontToUse, colour);
            columnsAdvanced += (posInToken - sliceCursor);
        }

        return columnsAdvanced;
    }

    void draw (CodeEditorComponent& owner, Graphics& g, const Font& fontToUse,
               const float rightClip, const float x, const int y,
               const int lineH, const float characterWidth,
               int docLine) const
    {
        const int numRows = getNumWrapRows();
        const Array<CodeEditorComponent::AtomicGlyphRun>* lineRuns
            = owner.atomicGlyphRunsForLine (docLine);

        if (numRows == 1 && wrapSegments.isEmpty())
        {
            // No wrap mode — original fast path, with optional atomic rewrite.
            AttributedString as;
            as.setJustification (Justification::centredLeft);

            int column = 0;
            int charPosInLine = 0;
            int nextRunIdx = 0;

            for (auto& token : tokens)
            {
                const float tokenX = x + (float) column * characterWidth;
                if (tokenX > rightClip)
                    break;

                const auto cleanText = token.text.initialSectionNotContaining ("\r\n");
                const Colour tokenColour = owner.getColourForTokenType (token.tokenType);

                if (lineRuns == nullptr)
                {
                    as.append (cleanText, fontToUse, tokenColour);
                    column += token.length;
                }
                else
                {
                    column += appendSliceWithAtomicRewrite (as, cleanText, charPosInLine,
                                                             0, jmin (cleanText.length(), token.length),
                                                             fontToUse, tokenColour,
                                                             lineRuns, nextRunIdx);
                }

                charPosInLine += token.length;
            }

            as.draw (g, { x, (float) y, (float) column * characterWidth + 10.0f, (float) lineH });
            return;
        }

        for (int row = 0; row < numRows; ++row)
        {
            const auto& seg = wrapSegments.getReference (row);
            AttributedString as;
            as.setJustification (Justification::centredLeft);

            int column = 0;
            int rowDrawColumn = 0;
            int nextRunIdx = 0;

            for (auto& token : tokens)
            {
                const int tokenStart = column;
                const int tokenEnd   = column + token.length;

                // Intersect [tokenStart, tokenEnd) with [seg.columnStart, seg.columnEnd).
                const int sliceFrom = jmax (tokenStart, seg.columnStart);
                const int sliceTo   = jmin (tokenEnd,   seg.columnEnd);

                if (sliceTo > sliceFrom)
                {
                    auto cleanText = token.text.initialSectionNotContaining ("\r\n");
                    const int startInToken = sliceFrom - tokenStart;
                    const int lenInToken   = sliceTo - sliceFrom;

                    if (startInToken < cleanText.length())
                    {
                        if (lineRuns == nullptr)
                        {
                            as.append (cleanText.substring (startInToken,
                                                            jmin (cleanText.length(), startInToken + lenInToken)),
                                       fontToUse, owner.getColourForTokenType (token.tokenType));
                            rowDrawColumn += lenInToken;
                        }
                        else
                        {
                            rowDrawColumn += appendSliceWithAtomicRewrite (
                                as, cleanText, tokenStart,
                                startInToken, jmin (cleanText.length(), startInToken + lenInToken),
                                fontToUse, owner.getColourForTokenType (token.tokenType),
                                lineRuns, nextRunIdx);
                        }
                    }
                }

                column = tokenEnd;

                if (column >= seg.columnEnd)
                    break;
            }

            const float rowY = (float) y + (float) row * (float) lineH;
            as.draw (g, { x, rowY, (float) rowDrawColumn * characterWidth + 10.0f, (float) lineH });
        }
    }

private:
    struct SyntaxToken
    {
        SyntaxToken (const String& t, const int len, const int type) noexcept
            : text (t), length (len), tokenType (type)
        {}

        bool operator== (const SyntaxToken& other) const noexcept
        {
            return tokenType == other.tokenType
                    && length == other.length
                    && text == other.text;
        }

        String text;
        int length;
        int tokenType;
    };

    Array<SyntaxToken> tokens;
    Array<WrapSegment> wrapSegments;  // empty = wrap off (single visual row)
    Array<AtomicColumnRange> atomColumnRanges;  // empty = no atoms on this line
    int highlightColumnStart = 0, highlightColumnEnd = 0;

    static void computeWrapSegments (const Array<SyntaxToken>& toks,
                                     int wrapColumnsAvailable,
                                     const Array<AtomicColumnRange>& atomColRanges,
                                     Array<WrapSegment>& out)
    {
        out.clearQuick();

        // Wrap off → leave segments empty (single-row mode).
        if (wrapColumnsAvailable <= 0)
            return;

        // Total columns post-tab-expansion.
        int totalColumns = 0;
        for (auto& t : toks)
            totalColumns += t.length;

        // No wrap needed → empty (single-row).
        if (totalColumns <= wrapColumnsAvailable)
            return;

        // Build a flat string of the line for whitespace-search; tabs are already
        // expanded to spaces in `toks`. We work in column space directly.
        String flat;
        flat.preallocateBytes ((size_t) totalColumns);
        for (auto& t : toks)
            flat += t.text.initialSectionNotContaining ("\r\n");

        const int len = flat.length();
        int segStart = 0;

        // Atom-safe break: a wrap break must not split an atom range. If
        // `breakAt` falls strictly inside any atom column range, snap to
        // atom's rawColumnStart. If that pushes the row before segStart,
        // fall back to atom's rawColumnEnd (atom belongs to this row, even
        // if the row exceeds wrapColumnsAvailable visually — atoms are
        // indivisible).
        auto snapBreakOutsideAtoms = [&] (int breakAt, int curSegStart) -> int
        {
            for (const auto& acr : atomColRanges)
            {
                if (breakAt > acr.rawColumnStart && breakAt < acr.rawColumnEnd)
                {
                    if (acr.rawColumnStart > curSegStart)
                        return acr.rawColumnStart;     // break before atom
                    return acr.rawColumnEnd;           // atom starts at row start; break after
                }
            }
            return breakAt;
        };

        while (segStart < len)
        {
            int hardEnd = jmin (len, segStart + wrapColumnsAvailable);

            if (hardEnd >= len)
            {
                out.add ({ segStart, len });
                break;
            }

            // Walk back from hardEnd to the last whitespace boundary in this window.
            int breakAt = -1;
            auto cp = flat.getCharPointer() + segStart;
            for (int i = (hardEnd - segStart) - 1; i >= 0; --i)
            {
                if (CharacterFunctions::isWhitespace (cp[i]))
                {
                    breakAt = segStart + i + 1; // break AFTER the whitespace
                    break;
                }
            }

            if (breakAt <= segStart)
                breakAt = hardEnd; // char-break fallback

            breakAt = snapBreakOutsideAtoms (breakAt, segStart);

            out.add ({ segStart, breakAt });
            segStart = breakAt;
        }

        // Final guard: if for any reason we produced 0 segments, emit one.
        if (out.isEmpty())
            out.add ({ 0, totalColumns });
    }

    static void createTokens (int startPosition, const String& lineText,
                              CodeDocument::Iterator& source,
                              CodeTokeniser& tokeniser,
                              Array<SyntaxToken>& newTokens)
    {
        CodeDocument::Iterator lastIterator (source);
        const int lineLength = lineText.length();

        for (;;)
        {
            int tokenType = tokeniser.readNextToken (source);
            int tokenStart = lastIterator.getPosition();
            int tokenEnd = source.getPosition();

            if (tokenEnd <= tokenStart)
                break;

            tokenEnd -= startPosition;

            if (tokenEnd > 0)
            {
                tokenStart -= startPosition;
                const int start = jmax (0, tokenStart);
                addToken (newTokens, lineText.substring (start, tokenEnd),
                          tokenEnd - start, tokenType);

                if (tokenEnd >= lineLength)
                    break;
            }

            lastIterator = source;
        }

        source = lastIterator;
    }

    static void replaceTabsWithSpaces (Array<SyntaxToken>& tokens, const int spacesPerTab)
    {
        int x = 0;

        for (auto& t : tokens)
        {
            for (;;)
            {
                const int tabPos = t.text.indexOfChar ('\t');
                if (tabPos < 0)
                    break;

                const int spacesNeeded = spacesPerTab - ((tabPos + x) % spacesPerTab);
                t.text = t.text.replaceSection (tabPos, 1, String::repeatedString (" ", spacesNeeded));
                t.length = t.text.length();
            }

            x += t.length;
        }
    }

    int indexToColumn (int index, const String& line, int tabSpaces) const noexcept
    {
        jassert (index <= line.length());

        auto t = line.getCharPointer();
        int col = 0;

        for (int i = 0; i < index; ++i)
        {
            if (t.getAndAdvance() != '\t')
                ++col;
            else
                col += tabSpaces - (col % tabSpaces);
        }

        return col;
    }

    // Atom-aware variant: returns column in DRAWN space (atoms expand to
    // displayWidthColumns). When index lands inside an atom, snaps to the
    // atom's start column — matches the math primitive in
    // CodeEditorComponent::indexToColumn (Phase 1 patch).
    int indexToColumnAtomic (int index, const String& line, int tabSpaces,
                              const Array<CodeEditorComponent::AtomicGlyphRun>* runs) const noexcept
    {
        if (runs == nullptr || runs->isEmpty())
            return indexToColumn (index, line, tabSpaces);

        jassert (index <= line.length());

        auto t = line.getCharPointer();
        int col = 0;
        int nextRunIdx = 0;

        int i = 0;
        while (i < index)
        {
            if (nextRunIdx < runs->size())
            {
                const auto& run = runs->getReference (nextRunIdx);
                if (i == run.charStartInLine)
                {
                    // Inside atom → snap to atom start.
                    if (index < run.charEndInLine)
                        return col;

                    col += run.displayWidthColumns;
                    for (int k = run.charStartInLine; k < run.charEndInLine; ++k)
                        if (! t.isEmpty()) t.getAndAdvance();
                    i = run.charEndInLine;
                    ++nextRunIdx;
                    continue;
                }
                if (i > run.charStartInLine)
                {
                    ++nextRunIdx;
                    continue;
                }
            }

            if (t.isEmpty()) break;

            if (t.getAndAdvance() != '\t')
                ++col;
            else
                col += tabSpaces - (col % tabSpaces);
            ++i;
        }

        return col;
    }

    static void addToken (Array<SyntaxToken>& dest, const String& text, int length, int type)
    {
        if (length > 1000)
        {
            // subdivide very long tokens to avoid unwieldy glyph sequences
            addToken (dest, text.substring (0, length / 2), length / 2, type);
            addToken (dest, text.substring (length / 2), length - length / 2, type);
        }
        else
        {
            dest.add (SyntaxToken (text, length, type));
        }
    }
};

namespace CodeEditorHelpers
{
    static int findFirstNonWhitespaceChar (StringRef line) noexcept
    {
        auto t = line.text;
        int i = 0;

        while (! t.isEmpty())
        {
            if (! t.isWhitespace())
                return i;

            ++t;
            ++i;
        }

        return 0;
    }
}

//==============================================================================
class CodeEditorComponent::Pimpl   : public Timer,
                                     public AsyncUpdater,
                                     public ScrollBar::Listener,
                                     public CodeDocument::Listener
{
public:
    Pimpl (CodeEditorComponent& ed) : owner (ed) {}

private:
    CodeEditorComponent& owner;

    void timerCallback() override        { owner.newTransaction(); }
    void handleAsyncUpdate() override    { owner.rebuildLineTokens(); }

    void scrollBarMoved (ScrollBar* scrollBarThatHasMoved, double newRangeStart) override
    {
        if (scrollBarThatHasMoved->isVertical())
            owner.scrollToLineInternal ((int) newRangeStart);
        else
            owner.scrollToColumnInternal (newRangeStart);
    }

    void codeDocumentTextInserted (const String& newText, int pos) override
    {
        owner.codeDocumentChanged (pos, pos + newText.length());
    }

    void codeDocumentTextDeleted (int start, int end) override
    {
        owner.codeDocumentChanged (start, end);
    }

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Pimpl)
};

//==============================================================================
class CodeEditorComponent::GutterComponent final : public Component
{
public:
    GutterComponent() {}

    void paint (Graphics& g) override
    {
        jassert (dynamic_cast<CodeEditorComponent*> (getParentComponent()) != nullptr);
        auto& editor = *static_cast<CodeEditorComponent*> (getParentComponent());

        g.fillAll (editor.findColour (CodeEditorComponent::backgroundColourId)
                    .overlaidWith (editor.findColour (lineNumberBackgroundId)));

        const int lineH = editor.lineHeight;
        const float lineHeightFloat = (float) lineH;

        auto lineNumberFont = editor.getFont().withHeight (jmin (13.0f, lineHeightFloat * 0.8f));
        auto w = (float) getWidth() - 2.0f;
        GlyphArrangement ga;

        if (editor.softWrapEnabled)
        {
            int yCursor = -editor.firstWrapRowOnLine * lineH;
            for (int i = 0; i < editor.lines.size(); ++i)
            {
                const int absLine = editor.firstLineOnScreen + i;
                if (absLine >= lastNumLines) break;

                // Line number on first wrap row only.
                ga.addFittedText (lineNumberFont, String (absLine + 1),
                                  0, (float) yCursor, w, lineHeightFloat,
                                  Justification::centredRight, 1, 0.2f);

                yCursor += editor.lines.getUnchecked (i)->getNumWrapRows() * lineH;
                if (yCursor > getHeight()) break;
            }
        }
        else
        {
            auto clip = g.getClipBounds();
            const int firstLineToDraw = jmax (0, clip.getY() / lineH);
            const int lastLineToDraw = jmin (editor.lines.size(), clip.getBottom() / lineH + 1,
                                             lastNumLines - editor.firstLineOnScreen);

            for (int i = firstLineToDraw; i < lastLineToDraw; ++i)
                ga.addFittedText (lineNumberFont, String (editor.firstLineOnScreen + i + 1),
                                  0, (float) (lineH * i), w, lineHeightFloat,
                                  Justification::centredRight, 1, 0.2f);
        }

        g.setColour (editor.findColour (lineNumberTextId));
        ga.draw (g);
    }

    void documentChanged (CodeDocument& doc, int newFirstLine)
    {
        auto newNumLines = doc.getNumLines();

        if (newNumLines != lastNumLines || firstLine != newFirstLine)
        {
            firstLine = newFirstLine;
            lastNumLines = newNumLines;
            repaint();
        }
    }

private:
    int firstLine = 0, lastNumLines = 0;
};


//==============================================================================
CodeEditorComponent::CodeEditorComponent (CodeDocument& doc, CodeTokeniser* const tokeniser)
    : document (doc),
      caretPos (doc, 0, 0),
      selectionStart (doc, 0, 0),
      selectionEnd (doc, 0, 0),
      codeTokeniser (tokeniser)
{
    pimpl.reset (new Pimpl (*this));

    caretPos.setPositionMaintained (true);
    selectionStart.setPositionMaintained (true);
    selectionEnd.setPositionMaintained (true);

    setOpaque (true);
    setMouseCursor (MouseCursor::IBeamCursor);
    setWantsKeyboardFocus (true);

    addAndMakeVisible (verticalScrollBar);
    verticalScrollBar.setSingleStepSize (1.0);

    addAndMakeVisible (horizontalScrollBar);
    horizontalScrollBar.setSingleStepSize (1.0);

    Font f (withDefaultMetrics (FontOptions { 12.0f }));
    f.setTypefaceName (Font::getDefaultMonospacedFontName());
    setFont (f);

    if (codeTokeniser != nullptr)
        setColourScheme (codeTokeniser->getDefaultColourScheme());

    setLineNumbersShown (true);

    verticalScrollBar.addListener (pimpl.get());
    horizontalScrollBar.addListener (pimpl.get());
    document.addListener (pimpl.get());

    lookAndFeelChanged();
}

CodeEditorComponent::~CodeEditorComponent()
{
    if (auto* peer = getPeer())
        peer->refreshTextInputTarget();

    document.removeListener (pimpl.get());
}

int CodeEditorComponent::getGutterSize() const noexcept
{
    return showLineNumbers ? 35 : 5;
}

void CodeEditorComponent::loadContent (const String& newContent)
{
    clearCachedIterators (0);
    document.replaceAllContent (newContent);
    document.clearUndoHistory();
    document.setSavePoint();
    caretPos.setPosition (0);
    selectionStart.setPosition (0);
    selectionEnd.setPosition (0);
    scrollToLine (0);
}

bool CodeEditorComponent::isTextInputActive() const
{
    return true;
}

void CodeEditorComponent::setTemporaryUnderlining (const Array<Range<int>>&)
{
    // TODO IME composition ranges not yet supported for this component
}

void CodeEditorComponent::setLineNumbersShown (const bool shouldBeShown)
{
    if (showLineNumbers != shouldBeShown)
    {
        showLineNumbers = shouldBeShown;
        gutter.reset();

        if (shouldBeShown)
        {
            gutter.reset (new GutterComponent());
            addAndMakeVisible (gutter.get());
        }

        resized();
    }
}

void CodeEditorComponent::setReadOnly (bool b) noexcept
{
    if (readOnly != b)
    {
        readOnly = b;

        if (b)
            removeChildComponent (caret.get());
        else
            addAndMakeVisible (caret.get());

        invalidateAccessibilityHandler();
    }
}

//==============================================================================
void CodeEditorComponent::resized()
{
    auto visibleWidth = getWidth() - scrollbarThickness - getGutterSize();
    const int hScrollbarHeight = softWrapEnabled ? 0 : scrollbarThickness;
    linesOnScreen   = jmax (1, (getHeight() - hScrollbarHeight) / lineHeight);
    columnsOnScreen = jmax (1, (int) ((float) visibleWidth / charWidth));
    recomputeWrapColumns();
    invalidateWrapCache();
    lines.clear();
    rebuildLineTokens();
    updateCaretPosition();

    if (gutter != nullptr)
        gutter->setBounds (0, 0, getGutterSize() - 2, getHeight());

    verticalScrollBar.setBounds (getWidth() - scrollbarThickness, 0,
                                 scrollbarThickness, getHeight() - hScrollbarHeight);

    horizontalScrollBar.setBounds (getGutterSize(), getHeight() - scrollbarThickness,
                                   visibleWidth, scrollbarThickness);
    horizontalScrollBar.setVisible (! softWrapEnabled);
    updateScrollBars();
}

void CodeEditorComponent::paint (Graphics& g)
{
    g.fillAll (findColour (CodeEditorComponent::backgroundColourId));

    const auto gutterSize = getGutterSize();
    const auto bottom = horizontalScrollBar.isVisible() ? horizontalScrollBar.getY() : getHeight();
    const auto right  = verticalScrollBar.isVisible()   ? verticalScrollBar.getX()   : getWidth();

    g.reduceClipRegion (gutterSize, 0, right - gutterSize, bottom);

    g.setFont (font);

    const auto x = (float) (gutterSize - xOffset * charWidth);
    const auto rightClip = (float) g.getClipBounds().getRight();

    // Compute Y for each cached line based on accumulated visual rows above it.
    // lines[0] starts at y = -firstWrapRowOnLine * lineHeight (so we can scroll
    // partway through a wrapped line).
    int yCursor = -firstWrapRowOnLine * lineHeight;

    {
        RectangleList<float> highlightArea;

        for (int i = 0; i < lines.size(); ++i)
        {
            const auto* line = lines.getUnchecked (i);
            const int rows = line->getNumWrapRows();
            const int lineYTop = yCursor;
            const int lineYBot = yCursor + rows * lineHeight;

            if (lineYBot >= 0 && lineYTop <= getHeight())
                highlightArea.add (line->getHighlightArea (x, lineYTop, lineHeight, charWidth));

            yCursor = lineYBot;
            if (yCursor > getHeight()) break;
        }

        g.setColour (findColour (CodeEditorComponent::highlightColourId));
        g.fillRectList (highlightArea);
    }

    yCursor = -firstWrapRowOnLine * lineHeight;
    for (int i = 0; i < lines.size(); ++i)
    {
        auto* line = lines.getUnchecked (i);
        const int rows = line->getNumWrapRows();
        const int lineYTop = yCursor;
        const int lineYBot = yCursor + rows * lineHeight;

        if (lineYBot >= 0 && lineYTop <= getHeight())
            line->draw (*this, g, font, rightClip, x, lineYTop, lineHeight, charWidth,
                        firstLineOnScreen + i);

        yCursor = lineYBot;
        if (yCursor > getHeight()) break;
    }
}

void CodeEditorComponent::setScrollbarThickness (const int thickness)
{
    if (scrollbarThickness != thickness)
    {
        scrollbarThickness = thickness;
        resized();
    }
}

void CodeEditorComponent::rebuildLineTokensAsync()
{
    pimpl->triggerAsyncUpdate();
}

void CodeEditorComponent::rebuildLineTokens()
{
    pimpl->cancelPendingUpdate();

    int numNeeded = linesOnScreen + 1;

    if (softWrapEnabled)
    {
        // Walk doc-lines from firstLineOnScreen, stop when accumulated visual rows
        // (minus firstWrapRowOnLine for the top one) cover the viewport.
        const int target = linesOnScreen + firstWrapRowOnLine + 1;
        int rows = 0;
        int count = 0;
        for (int line = firstLineOnScreen; line < document.getNumLines() && rows < target; ++line)
        {
            rows += getNumWrapRowsForLine (line);
            ++count;
        }
        numNeeded = jmax (1, count);
    }

    auto minLineToRepaint = numNeeded;
    int maxLineToRepaint = 0;

    if (numNeeded != lines.size())
    {
        lines.clear();

        for (int i = numNeeded; --i >= 0;)
            lines.add (new CodeEditorLine());

        minLineToRepaint = 0;
        maxLineToRepaint = numNeeded;
    }

    jassert (numNeeded == lines.size());

    CodeDocument::Iterator source (document);
    getIteratorForPosition (CodeDocument::Position (document, firstLineOnScreen, 0).getPosition(), source);

    for (int i = 0; i < numNeeded; ++i)
    {
        const int docLine = firstLineOnScreen + i;
        if (lines.getUnchecked (i)->update (document, docLine, source, codeTokeniser,
                                           spacesPerTab, selectionStart, selectionEnd,
                                           softWrapEnabled ? wrapColumns : 0,
                                           atomicGlyphRunsForLine (docLine)))
        {
            minLineToRepaint = jmin (minLineToRepaint, i);
            maxLineToRepaint = jmax (maxLineToRepaint, i);
        }
    }

    if (minLineToRepaint <= maxLineToRepaint)
        repaint (0, lineHeight * minLineToRepaint - 1,
                 verticalScrollBar.getX(), lineHeight * (1 + maxLineToRepaint - minLineToRepaint) + 2);

    if (gutter != nullptr)
        gutter->documentChanged (document, firstLineOnScreen);
}

void CodeEditorComponent::codeDocumentChanged (const int startIndex, const int endIndex)
{
    const CodeDocument::Position affectedTextStart (document, startIndex);
    const CodeDocument::Position affectedTextEnd (document, endIndex);

    if (softWrapEnabled)
        invalidateWrapCache();

    retokenise (startIndex, endIndex);

    updateCaretPosition();
    columnToTryToMaintain = -1;

    if (affectedTextEnd.getPosition() >= selectionStart.getPosition()
         && affectedTextStart.getPosition() <= selectionEnd.getPosition())
        deselectAll();

    if (shouldFollowDocumentChanges)
        if (caretPos.getPosition() > affectedTextEnd.getPosition()
            || caretPos.getPosition() < affectedTextStart.getPosition())
            moveCaretTo (affectedTextStart, false);

    updateScrollBars();
}

void CodeEditorComponent::retokenise (int startIndex, [[maybe_unused]] int endIndex)
{
    const CodeDocument::Position affectedTextStart (document, startIndex);

    clearCachedIterators (affectedTextStart.getLineNumber());

    rebuildLineTokensAsync();
}

//==============================================================================
void CodeEditorComponent::updateCaretPosition()
{
    if (caret != nullptr)
    {
        caret->setCaretPosition (getCharacterBounds (getCaretPos()));

        if (auto* handler = getAccessibilityHandler())
            handler->notifyAccessibilityEvent (AccessibilityEvent::textSelectionChanged);
    }
}

void CodeEditorComponent::moveCaretTo (const CodeDocument::Position& newPos, const bool highlighting)
{
    caretPos = newPos;
    columnToTryToMaintain = -1;
    bool selectionWasActive = isHighlightActive();

    if (highlighting)
    {
        if (dragType == notDragging)
        {
            auto oldCaretPos = caretPos.getPosition();
            auto isStart = std::abs (oldCaretPos - selectionStart.getPosition())
                            < std::abs (oldCaretPos - selectionEnd.getPosition());

            dragType = isStart ? draggingSelectionStart : draggingSelectionEnd;
        }

        if (dragType == draggingSelectionStart)
        {
            if (selectionEnd.getPosition() < caretPos.getPosition())
            {
                setSelection (selectionEnd, caretPos);
                dragType = draggingSelectionEnd;
            }
            else
            {
                setSelection (caretPos, selectionEnd);
            }
        }
        else
        {
            if (caretPos.getPosition() < selectionStart.getPosition())
            {
                setSelection (caretPos, selectionStart);
                dragType = draggingSelectionStart;
            }
            else
            {
                setSelection (selectionStart, caretPos);
            }
        }

        rebuildLineTokensAsync();
    }
    else
    {
        deselectAll();
    }

    updateCaretPosition();
    scrollToKeepCaretOnScreen();
    updateScrollBars();
    caretPositionMoved();

    if (auto* handler = getAccessibilityHandler())
        handler->notifyAccessibilityEvent (AccessibilityEvent::textChanged);

    if (appCommandManager != nullptr && selectionWasActive != isHighlightActive())
        appCommandManager->commandStatusChanged();
}

void CodeEditorComponent::deselectAll()
{
    if (isHighlightActive())
        rebuildLineTokensAsync();

    setSelection (caretPos, caretPos);
    dragType = notDragging;
}

void CodeEditorComponent::updateScrollBars()
{
    if (softWrapEnabled)
    {
        const int total = totalVisualRows();
        const int currentTopVisualRow = countVisualRowsBefore (firstLineOnScreen) + firstWrapRowOnLine;
        verticalScrollBar.setRangeLimits (0, jmax (total, currentTopVisualRow + linesOnScreen));
        verticalScrollBar.setCurrentRange (currentTopVisualRow, linesOnScreen);

        horizontalScrollBar.setRangeLimits (0, columnsOnScreen);
        horizontalScrollBar.setCurrentRange (0, columnsOnScreen);
    }
    else
    {
        verticalScrollBar.setRangeLimits (0, jmax (document.getNumLines(), firstLineOnScreen + linesOnScreen));
        verticalScrollBar.setCurrentRange (firstLineOnScreen, linesOnScreen);

        horizontalScrollBar.setRangeLimits (0, jmax ((double) document.getMaximumLineLength(), xOffset + columnsOnScreen));
        horizontalScrollBar.setCurrentRange (xOffset, columnsOnScreen);
    }
}

void CodeEditorComponent::scrollToLineInternal (int newFirstLineOnScreen)
{
    if (softWrapEnabled)
    {
        // newFirstLineOnScreen is interpreted as a visual row index from doc-start.
        const int totalVis = totalVisualRows();
        const int targetVisualRow = jlimit (0, jmax (0, totalVis - 1), newFirstLineOnScreen);

        int newDocLine = 0, newWrapRow = 0;
        resolveVisualRowToDocPos (targetVisualRow, newDocLine, newWrapRow);

        if (newDocLine != firstLineOnScreen || newWrapRow != firstWrapRowOnLine)
        {
            firstLineOnScreen = newDocLine;
            firstWrapRowOnLine = newWrapRow;
            updateCaretPosition();

            updateCachedIterators (firstLineOnScreen);
            rebuildLineTokensAsync();
            pimpl->handleUpdateNowIfNeeded();

            editorViewportPositionChanged();
        }
        return;
    }

    newFirstLineOnScreen = jlimit (0, jmax (0, document.getNumLines() - 1),
                                   newFirstLineOnScreen);

    if (newFirstLineOnScreen != firstLineOnScreen)
    {
        firstLineOnScreen = newFirstLineOnScreen;
        updateCaretPosition();

        updateCachedIterators (firstLineOnScreen);
        rebuildLineTokensAsync();
        pimpl->handleUpdateNowIfNeeded();

        editorViewportPositionChanged();
    }
}

void CodeEditorComponent::scrollToColumnInternal (double column)
{
    const double newOffset = jlimit (0.0, document.getMaximumLineLength() + 3.0, column);

    if (! approximatelyEqual (xOffset, newOffset))
    {
        xOffset = newOffset;
        updateCaretPosition();
        repaint();
    }
}

void CodeEditorComponent::scrollToLine (int newFirstLineOnScreen)
{
    scrollToLineInternal (newFirstLineOnScreen);
    updateScrollBars();
}

void CodeEditorComponent::scrollToColumn (int newFirstColumnOnScreen)
{
    scrollToColumnInternal (newFirstColumnOnScreen);
    updateScrollBars();
}

void CodeEditorComponent::scrollBy (int deltaLines)
{
    if (softWrapEnabled)
    {
        const int currentTopVis = countVisualRowsBefore (firstLineOnScreen) + firstWrapRowOnLine;
        scrollToLine (currentTopVis + deltaLines);
        return;
    }
    scrollToLine (firstLineOnScreen + deltaLines);
}

void CodeEditorComponent::scrollToKeepLinesOnScreen (Range<int> rangeToShow)
{
    if (softWrapEnabled)
    {
        // rangeToShow is in doc-line space; project onto visual rows.
        const int caretLine = rangeToShow.getStart();
        const int caretVisualRow = countVisualRowsBefore (caretLine);
        const int currentTopVis  = countVisualRowsBefore (firstLineOnScreen) + firstWrapRowOnLine;

        if (caretVisualRow < currentTopVis)
            scrollBy (caretVisualRow - currentTopVis);
        else if (caretVisualRow >= currentTopVis + linesOnScreen)
            scrollBy (caretVisualRow - (currentTopVis + linesOnScreen - 1));
        return;
    }

    if (rangeToShow.getStart() < firstLineOnScreen)
        scrollBy (rangeToShow.getStart() - firstLineOnScreen);
    else if (rangeToShow.getEnd() >= firstLineOnScreen + linesOnScreen)
        scrollBy (rangeToShow.getEnd() - (firstLineOnScreen + linesOnScreen - 1));
}

void CodeEditorComponent::scrollToKeepCaretOnScreen()
{
    if (getWidth() > 0 && getHeight() > 0)
    {
        auto caretLine = caretPos.getLineNumber();

        if (softWrapEnabled)
        {
            const int caretWrapRow = getWrapRowForIndex (caretLine, caretPos.getIndexInLine());
            const int caretVisualRow = countVisualRowsBefore (caretLine) + caretWrapRow;
            const int currentTopVis  = countVisualRowsBefore (firstLineOnScreen) + firstWrapRowOnLine;

            if (caretVisualRow < currentTopVis)
                scrollBy (caretVisualRow - currentTopVis);
            else if (caretVisualRow >= currentTopVis + linesOnScreen)
                scrollBy (caretVisualRow - (currentTopVis + linesOnScreen - 1));
            return;
        }

        scrollToKeepLinesOnScreen ({ caretLine, caretLine });

        auto column = indexToColumn (caretPos.getLineNumber(), caretPos.getIndexInLine());

        if (column >= xOffset + columnsOnScreen - 1)
            scrollToColumn (column + 1 - columnsOnScreen);
        else if (column < xOffset)
            scrollToColumn (column);
    }
}

Rectangle<int> CodeEditorComponent::getCharacterBounds (const CodeDocument::Position& pos) const
{
    if (softWrapEnabled)
    {
        const int docLine = pos.getLineNumber();
        const int wrapRow = getWrapRowForIndex (docLine, pos.getIndexInLine());
        const int colInRow = getColumnInRowForIndex (docLine, pos.getIndexInLine());
        const int visualRow = getVisualRowOffsetFromTop (docLine, wrapRow);

        return { roundToInt ((float) getGutterSize() + (float) colInRow * charWidth),
                 visualRow * lineHeight,
                 roundToInt (charWidth),
                 lineHeight };
    }

    return { roundToInt ((getGutterSize() - xOffset * charWidth) + (float) indexToColumn (pos.getLineNumber(), pos.getIndexInLine()) * charWidth),
             (pos.getLineNumber() - firstLineOnScreen) * lineHeight,
             roundToInt (charWidth),
             lineHeight };
}

CodeDocument::Position CodeEditorComponent::getPositionAt (int x, int y) const
{
    if (softWrapEnabled)
    {
        const int visualRow = y / lineHeight;
        // Compose: visualRow is offset from viewport top. firstWrapRowOnLine
        // means lines[0] starts visually at -firstWrapRowOnLine.
        const int rowsFromDocStart = countVisualRowsBefore (firstLineOnScreen) + firstWrapRowOnLine + visualRow;

        int docLine = 0, wrapRow = 0;
        resolveVisualRowToDocPos (rowsFromDocStart, docLine, wrapRow);

        const int colInRow = jmax (0, roundToInt ((x - (float) getGutterSize()) / charWidth));
        const int index = getIndexForRowAndColumn (docLine, wrapRow, colInRow);

        return CodeDocument::Position (document, docLine, index);
    }

    const int line = y / lineHeight + firstLineOnScreen;
    const int column = roundToInt ((x - (getGutterSize() - xOffset * charWidth)) / charWidth);
    const int index = columnToIndex (line, column);

    return CodeDocument::Position (document, line, index);
}

int CodeEditorComponent::getCharIndexForPoint (Point<int> point) const
{
    return getPositionAt (point.x, point.y).getPosition();
}

RectangleList<int> CodeEditorComponent::getTextBounds (Range<int> textRange) const
{
    RectangleList<int> localRects;

    const CodeDocument::Position startPosition (document, textRange.getStart());
    const CodeDocument::Position endPosition   (document, textRange.getEnd());

    for (int line = startPosition.getLineNumber(); line <= endPosition.getLineNumber(); ++line)
    {
        const CodeDocument::Position lineStartColumn0 { document, line, 0 };

        const auto lineStart = line == startPosition.getLineNumber() ? lineStartColumn0.movedBy (startPosition.getIndexInLine())
                                                                     : lineStartColumn0;

        const CodeDocument::Position lineEnd { document, line, line == endPosition.getLineNumber() ? endPosition.getIndexInLine()
                                                                                                   : document.getLine (line).length() };

        if (softWrapEnabled)
        {
            // For each wrap row spanned, emit a rect.
            const int startRow = getWrapRowForIndex (line, lineStart.getIndexInLine());
            const int endRow   = getWrapRowForIndex (line, lineEnd.getIndexInLine());

            for (int row = startRow; row <= endRow; ++row)
            {
                const int visualRow = getVisualRowOffsetFromTop (line, row);
                const int y = visualRow * lineHeight;

                const int xStart = (row == startRow)
                                       ? roundToInt ((float) getGutterSize() + (float) getColumnInRowForIndex (line, lineStart.getIndexInLine()) * charWidth)
                                       : getGutterSize();
                const int xEnd   = (row == endRow)
                                       ? roundToInt ((float) getGutterSize() + (float) getColumnInRowForIndex (line, lineEnd.getIndexInLine()) * charWidth)
                                       : roundToInt ((float) getGutterSize() + (float) wrapColumns * charWidth);

                localRects.add (xStart, y, jmax (1, xEnd - xStart), getLineHeight());
            }
        }
        else
        {
            const auto startPos = getCharacterBounds (lineStart).getTopLeft();
            const auto endPos   = getCharacterBounds (lineEnd)  .getTopLeft();

            localRects.add (startPos.x, startPos.y, jmax (1, endPos.x - startPos.x), getLineHeight());
        }
    }

    return localRects;
}

//==============================================================================
void CodeEditorComponent::insertTextAtCaret (const String& newText)
{
    insertText (newText);
}

void CodeEditorComponent::insertText (const String& newText)
{
    if (! readOnly)
    {
        document.deleteSection (selectionStart, selectionEnd);

        if (newText.isNotEmpty())
            document.insertText (caretPos, newText);

        scrollToKeepCaretOnScreen();
        caretPositionMoved();

        if (auto* handler = getAccessibilityHandler())
            handler->notifyAccessibilityEvent (AccessibilityEvent::textChanged);
    }
}

void CodeEditorComponent::insertTabAtCaret()
{
    if (! readOnly)
    {
        if (CharacterFunctions::isWhitespace (caretPos.getCharacter())
             && caretPos.getLineNumber() == caretPos.movedBy (1).getLineNumber())
        {
            moveCaretTo (document.findWordBreakAfter (caretPos), false);
        }

        if (useSpacesForTabs)
        {
            auto caretCol = indexToColumn (caretPos.getLineNumber(), caretPos.getIndexInLine());
            auto spacesNeeded = spacesPerTab - (caretCol % spacesPerTab);
            insertTextAtCaret (String::repeatedString (" ", spacesNeeded));
        }
        else
        {
            insertTextAtCaret ("\t");
        }
    }
}

bool CodeEditorComponent::deleteWhitespaceBackwardsToTabStop()
{
    if (getHighlightedRegion().isEmpty() && ! readOnly)
    {
        for (;;)
        {
            auto currentColumn = indexToColumn (caretPos.getLineNumber(), caretPos.getIndexInLine());

            if (currentColumn <= 0 || (currentColumn % spacesPerTab) == 0)
                break;

            moveCaretLeft (false, true);
        }

        auto selected = getTextInRange (getHighlightedRegion());

        if (selected.isNotEmpty() && selected.trim().isEmpty())
        {
            cut();
            return true;
        }
    }

    return false;
}

void CodeEditorComponent::indentSelection()     { indentSelectedLines ( spacesPerTab); }
void CodeEditorComponent::unindentSelection()   { indentSelectedLines (-spacesPerTab); }

void CodeEditorComponent::indentSelectedLines (const int spacesToAdd)
{
    if (! readOnly)
    {
        newTransaction();

        CodeDocument::Position oldSelectionStart (selectionStart), oldSelectionEnd (selectionEnd), oldCaret (caretPos);
        oldSelectionStart.setPositionMaintained (true);
        oldSelectionEnd.setPositionMaintained (true);
        oldCaret.setPositionMaintained (true);

        const int lineStart = selectionStart.getLineNumber();
        int lineEnd = selectionEnd.getLineNumber();

        if (lineEnd > lineStart && selectionEnd.getIndexInLine() == 0)
            --lineEnd;

        for (int line = lineStart; line <= lineEnd; ++line)
        {
            auto lineText = document.getLine (line);
            auto nonWhitespaceStart = CodeEditorHelpers::findFirstNonWhitespaceChar (lineText);

            if (nonWhitespaceStart > 0 || lineText.trimStart().isNotEmpty())
            {
                const CodeDocument::Position wsStart (document, line, 0);
                const CodeDocument::Position wsEnd   (document, line, nonWhitespaceStart);

                const int numLeadingSpaces = indexToColumn (line, wsEnd.getIndexInLine());
                const int newNumLeadingSpaces = jmax (0, numLeadingSpaces + spacesToAdd);

                if (newNumLeadingSpaces != numLeadingSpaces)
                {
                    document.deleteSection (wsStart, wsEnd);
                    document.insertText (wsStart, getTabString (newNumLeadingSpaces));
                }
            }
        }

        setSelection (oldSelectionStart, oldSelectionEnd);

        if (caretPos != oldCaret)
        {
            caretPos = oldCaret;

            if (auto* handler = getAccessibilityHandler())
                handler->notifyAccessibilityEvent (AccessibilityEvent::textChanged);
        }
    }
}

void CodeEditorComponent::cut()
{
    insertText ({});
}

bool CodeEditorComponent::copyToClipboard()
{
    newTransaction();
    auto selection = document.getTextBetween (selectionStart, selectionEnd);

    if (selection.isNotEmpty())
        SystemClipboard::copyTextToClipboard (selection);

    return true;
}

bool CodeEditorComponent::cutToClipboard()
{
    copyToClipboard();
    cut();
    newTransaction();
    return true;
}

bool CodeEditorComponent::pasteFromClipboard()
{
    newTransaction();
    auto clip = SystemClipboard::getTextFromClipboard();

    if (clip.isNotEmpty())
        insertText (clip);

    newTransaction();
    return true;
}

bool CodeEditorComponent::moveCaretLeft (const bool moveInWholeWordSteps, const bool selecting)
{
    newTransaction();

    if (selecting && dragType == notDragging)
    {
        selectRegion (CodeDocument::Position (selectionEnd), CodeDocument::Position (selectionStart));
        dragType = draggingSelectionStart;
    }

    if (isHighlightActive() && ! (selecting || moveInWholeWordSteps))
    {
        moveCaretTo (selectionStart, false);
        return true;
    }

    if (moveInWholeWordSteps)
        moveCaretTo (document.findWordBreakBefore (caretPos), selecting);
    else
        moveCaretTo (caretPos.movedBy (-1), selecting);

    return true;
}

bool CodeEditorComponent::moveCaretRight (const bool moveInWholeWordSteps, const bool selecting)
{
    newTransaction();

    if (selecting && dragType == notDragging)
    {
        selectRegion (CodeDocument::Position (selectionStart), CodeDocument::Position (selectionEnd));
        dragType = draggingSelectionEnd;
    }

    if (isHighlightActive() && ! (selecting || moveInWholeWordSteps))
    {
        moveCaretTo (selectionEnd, false);
        return true;
    }

    if (moveInWholeWordSteps)
        moveCaretTo (document.findWordBreakAfter (caretPos), selecting);
    else
        moveCaretTo (caretPos.movedBy (1), selecting);

    return true;
}

void CodeEditorComponent::moveLineDelta (const int delta, const bool selecting)
{
    CodeDocument::Position pos (caretPos);

    if (softWrapEnabled)
    {
        const int curLine = pos.getLineNumber();
        const int curWrapRow = getWrapRowForIndex (curLine, pos.getIndexInLine());

        if (columnToTryToMaintain < 0)
            columnToTryToMaintain = getColumnInRowForIndex (curLine, pos.getIndexInLine());

        // Walk |delta| visual rows in the requested direction.
        int targetLine = curLine;
        int targetWrapRow = curWrapRow;
        int remaining = delta;

        while (remaining > 0)
        {
            const int rowsInThis = getNumWrapRowsForLine (targetLine);
            if (targetWrapRow + 1 < rowsInThis)
            {
                ++targetWrapRow;
            }
            else if (targetLine + 1 < document.getNumLines())
            {
                ++targetLine;
                targetWrapRow = 0;
            }
            else
            {
                break;
            }
            --remaining;
        }
        while (remaining < 0)
        {
            if (targetWrapRow > 0)
            {
                --targetWrapRow;
            }
            else if (targetLine > 0)
            {
                --targetLine;
                targetWrapRow = jmax (0, getNumWrapRowsForLine (targetLine) - 1);
            }
            else
            {
                break;
            }
            ++remaining;
        }

        const int newIndex = getIndexForRowAndColumn (targetLine, targetWrapRow, columnToTryToMaintain);
        pos.setLineAndIndex (targetLine, newIndex);

        auto colToMaintain = columnToTryToMaintain;
        moveCaretTo (pos, selecting);
        columnToTryToMaintain = colToMaintain;
        return;
    }

    auto newLineNum = pos.getLineNumber() + delta;

    if (columnToTryToMaintain < 0)
        columnToTryToMaintain = indexToColumn (pos.getLineNumber(), pos.getIndexInLine());

    pos.setLineAndIndex (newLineNum, columnToIndex (newLineNum, columnToTryToMaintain));

    auto colToMaintain = columnToTryToMaintain;
    moveCaretTo (pos, selecting);
    columnToTryToMaintain = colToMaintain;
}

bool CodeEditorComponent::moveCaretDown (const bool selecting)
{
    newTransaction();

    if (caretPos.getLineNumber() == document.getNumLines() - 1)
        moveCaretTo (CodeDocument::Position (document, std::numeric_limits<int>::max(), std::numeric_limits<int>::max()), selecting);
    else
        moveLineDelta (1, selecting);

    return true;
}

bool CodeEditorComponent::moveCaretUp (const bool selecting)
{
    newTransaction();

    if (caretPos.getLineNumber() == 0)
        moveCaretTo (CodeDocument::Position (document, 0, 0), selecting);
    else
        moveLineDelta (-1, selecting);

    return true;
}

bool CodeEditorComponent::pageDown (const bool selecting)
{
    newTransaction();
    scrollBy (jlimit (0, linesOnScreen, 1 + document.getNumLines() - firstLineOnScreen - linesOnScreen));
    moveLineDelta (linesOnScreen, selecting);
    return true;
}

bool CodeEditorComponent::pageUp (const bool selecting)
{
    newTransaction();
    scrollBy (-linesOnScreen);
    moveLineDelta (-linesOnScreen, selecting);
    return true;
}

bool CodeEditorComponent::scrollUp()
{
    newTransaction();
    scrollBy (1);

    if (caretPos.getLineNumber() < firstLineOnScreen)
        moveLineDelta (1, false);

    return true;
}

bool CodeEditorComponent::scrollDown()
{
    newTransaction();
    scrollBy (-1);

    if (caretPos.getLineNumber() >= firstLineOnScreen + linesOnScreen)
        moveLineDelta (-1, false);

    return true;
}

bool CodeEditorComponent::moveCaretToTop (const bool selecting)
{
    newTransaction();
    moveCaretTo (CodeDocument::Position (document, 0, 0), selecting);
    return true;
}

bool CodeEditorComponent::moveCaretToStartOfLine (const bool selecting)
{
    newTransaction();

    int index = CodeEditorHelpers::findFirstNonWhitespaceChar (caretPos.getLineText());

    if (index >= caretPos.getIndexInLine() && caretPos.getIndexInLine() > 0)
        index = 0;

    moveCaretTo (CodeDocument::Position (document, caretPos.getLineNumber(), index), selecting);
    return true;
}

bool CodeEditorComponent::moveCaretToEnd (const bool selecting)
{
    newTransaction();
    moveCaretTo (CodeDocument::Position (document, std::numeric_limits<int>::max(),
                                         std::numeric_limits<int>::max()), selecting);
    return true;
}

bool CodeEditorComponent::moveCaretToEndOfLine (const bool selecting)
{
    newTransaction();
    moveCaretTo (CodeDocument::Position (document, caretPos.getLineNumber(),
                                         std::numeric_limits<int>::max()), selecting);
    return true;
}

bool CodeEditorComponent::deleteBackwards (const bool moveInWholeWordSteps)
{
    if (moveInWholeWordSteps)
    {
        cut(); // in case something is already highlighted
        moveCaretTo (document.findWordBreakBefore (caretPos), true);
    }
    else if (selectionStart == selectionEnd && ! skipBackwardsToPreviousTab())
    {
        selectionStart.moveBy (-1);
    }

    cut();
    return true;
}

bool CodeEditorComponent::skipBackwardsToPreviousTab()
{
    auto currentLineText = caretPos.getLineText().removeCharacters ("\r\n");
    auto currentIndex = caretPos.getIndexInLine();

    if (currentLineText.isNotEmpty() && currentLineText.length() == currentIndex)
    {
        const int currentLine = caretPos.getLineNumber();
        const int currentColumn = indexToColumn (currentLine, currentIndex);
        const int previousTabColumn = (currentColumn - 1) - ((currentColumn - 1) % spacesPerTab);
        const int previousTabIndex = columnToIndex (currentLine, previousTabColumn);

        if (currentLineText.substring (previousTabIndex, currentIndex).trim().isEmpty())
        {
            selectionStart.moveBy (previousTabIndex - currentIndex);
            return true;
        }
    }

    return false;
}

bool CodeEditorComponent::deleteForwards (const bool moveInWholeWordSteps)
{
    if (moveInWholeWordSteps)
    {
        cut(); // in case something is already highlighted
        moveCaretTo (document.findWordBreakAfter (caretPos), true);
    }
    else
    {
        if (selectionStart == selectionEnd)
            selectionEnd.moveBy (1);
        else
            newTransaction();
    }

    cut();
    return true;
}

bool CodeEditorComponent::selectAll()
{
    newTransaction();
    selectRegion (CodeDocument::Position (document, std::numeric_limits<int>::max(),
                                          std::numeric_limits<int>::max()),
                  CodeDocument::Position (document, 0, 0));
    return true;
}

void CodeEditorComponent::selectRegion (const CodeDocument::Position& start,
                                        const CodeDocument::Position& end)
{
    moveCaretTo (start, false);
    moveCaretTo (end, true);
}

//==============================================================================
bool CodeEditorComponent::undo()
{
    if (readOnly)
        return false;

    ScopedValueSetter<bool> svs (shouldFollowDocumentChanges, true, false);
    document.undo();
    scrollToKeepCaretOnScreen();
    return true;
}

bool CodeEditorComponent::redo()
{
    if (readOnly)
        return false;

    ScopedValueSetter<bool> svs (shouldFollowDocumentChanges, true, false);
    document.redo();
    scrollToKeepCaretOnScreen();
    return true;
}

void CodeEditorComponent::newTransaction()
{
    document.newTransaction();
    pimpl->startTimer (600);
}

void CodeEditorComponent::setCommandManager (ApplicationCommandManager* newManager) noexcept
{
    appCommandManager = newManager;
}

//==============================================================================
Range<int> CodeEditorComponent::getHighlightedRegion() const
{
    return { selectionStart.getPosition(),
             selectionEnd.getPosition() };
}

bool CodeEditorComponent::isHighlightActive() const noexcept
{
    return selectionStart != selectionEnd;
}

void CodeEditorComponent::setHighlightedRegion (const Range<int>& newRange)
{
    if (newRange == getHighlightedRegion())
        return;

    const auto cursorAtStart = newRange.getEnd() == getHighlightedRegion().getStart()
                            || newRange.getEnd() == getHighlightedRegion().getEnd();
    selectRegion (CodeDocument::Position (document, cursorAtStart ? newRange.getEnd() : newRange.getStart()),
                  CodeDocument::Position (document, cursorAtStart ? newRange.getStart() : newRange.getEnd()));
}

String CodeEditorComponent::getTextInRange (const Range<int>& range) const
{
    return document.getTextBetween (CodeDocument::Position (document, range.getStart()),
                                    CodeDocument::Position (document, range.getEnd()));
}

//==============================================================================
bool CodeEditorComponent::keyPressed (const KeyPress& key)
{
    if (! TextEditorKeyMapper<CodeEditorComponent>::invokeKeyFunction (*this, key))
    {
        if (readOnly)
            return false;

        if (key == KeyPress::tabKey || key.getTextCharacter() == '\t')      handleTabKey();
        else if (key == KeyPress::returnKey)                                handleReturnKey();
        else if (key == KeyPress::escapeKey)                                handleEscapeKey();
        else if (key == KeyPress ('[', ModifierKeys::commandModifier, 0))   unindentSelection();
        else if (key == KeyPress (']', ModifierKeys::commandModifier, 0))   indentSelection();
        else if (key.getTextCharacter() >= ' ')                             insertTextAtCaret (String::charToString (key.getTextCharacter()));
        else                                                                return false;
    }

    pimpl->handleUpdateNowIfNeeded();
    return true;
}

void CodeEditorComponent::handleReturnKey()
{
    insertTextAtCaret (document.getNewLineCharacters());
}

void CodeEditorComponent::handleTabKey()
{
    insertTabAtCaret();
}

void CodeEditorComponent::handleEscapeKey()
{
    newTransaction();
}

void CodeEditorComponent::editorViewportPositionChanged()
{
}

void CodeEditorComponent::caretPositionMoved()
{
}

//==============================================================================
ApplicationCommandTarget* CodeEditorComponent::getNextCommandTarget()
{
    return findFirstTargetParentComponent();
}

void CodeEditorComponent::getAllCommands (Array<CommandID>& commands)
{
    const CommandID ids[] = { StandardApplicationCommandIDs::cut,
                              StandardApplicationCommandIDs::copy,
                              StandardApplicationCommandIDs::paste,
                              StandardApplicationCommandIDs::del,
                              StandardApplicationCommandIDs::selectAll,
                              StandardApplicationCommandIDs::undo,
                              StandardApplicationCommandIDs::redo };

    commands.addArray (ids, numElementsInArray (ids));
}

void CodeEditorComponent::getCommandInfo (const CommandID commandID, ApplicationCommandInfo& result)
{
    const bool anythingSelected = isHighlightActive();

    switch (commandID)
    {
        case StandardApplicationCommandIDs::cut:
            result.setInfo (TRANS ("Cut"), TRANS ("Copies the currently selected text to the clipboard and deletes it."), "Editing", 0);
            result.setActive (anythingSelected && ! readOnly);
            result.defaultKeypresses.add (KeyPress ('x', ModifierKeys::commandModifier, 0));
            break;

        case StandardApplicationCommandIDs::copy:
            result.setInfo (TRANS ("Copy"), TRANS ("Copies the currently selected text to the clipboard."), "Editing", 0);
            result.setActive (anythingSelected);
            result.defaultKeypresses.add (KeyPress ('c', ModifierKeys::commandModifier, 0));
            break;

        case StandardApplicationCommandIDs::paste:
            result.setInfo (TRANS ("Paste"), TRANS ("Inserts text from the clipboard."), "Editing", 0);
            result.setActive (! readOnly);
            result.defaultKeypresses.add (KeyPress ('v', ModifierKeys::commandModifier, 0));
            break;

        case StandardApplicationCommandIDs::del:
            result.setInfo (TRANS ("Delete"), TRANS ("Deletes any selected text."), "Editing", 0);
            result.setActive (anythingSelected && ! readOnly);
            break;

        case StandardApplicationCommandIDs::selectAll:
            result.setInfo (TRANS ("Select All"), TRANS ("Selects all the text in the editor."), "Editing", 0);
            result.defaultKeypresses.add (KeyPress ('a', ModifierKeys::commandModifier, 0));
            break;

        case StandardApplicationCommandIDs::undo:
            result.setInfo (TRANS ("Undo"), TRANS ("Undo"), "Editing", 0);
            result.defaultKeypresses.add (KeyPress ('z', ModifierKeys::commandModifier, 0));
            result.setActive (document.getUndoManager().canUndo() && ! readOnly);
            break;

        case StandardApplicationCommandIDs::redo:
            result.setInfo (TRANS ("Redo"), TRANS ("Redo"), "Editing", 0);
            result.defaultKeypresses.add (KeyPress ('z', ModifierKeys::commandModifier | ModifierKeys::shiftModifier, 0));
            result.setActive (document.getUndoManager().canRedo() && ! readOnly);
            break;

        default:
            break;
    }
}

bool CodeEditorComponent::perform (const InvocationInfo& info)
{
    return performCommand (info.commandID);
}

void CodeEditorComponent::lookAndFeelChanged()
{
    caret.reset (getLookAndFeel().createCaretComponent (this));
    addAndMakeVisible (caret.get());
}

bool CodeEditorComponent::performCommand (const CommandID commandID)
{
    switch (commandID)
    {
        case StandardApplicationCommandIDs::cut:        cutToClipboard(); break;
        case StandardApplicationCommandIDs::copy:       copyToClipboard(); break;
        case StandardApplicationCommandIDs::paste:      pasteFromClipboard(); break;
        case StandardApplicationCommandIDs::del:        cut(); break;
        case StandardApplicationCommandIDs::selectAll:  selectAll(); break;
        case StandardApplicationCommandIDs::undo:       undo(); break;
        case StandardApplicationCommandIDs::redo:       redo(); break;
        default:                                        return false;
    }

    return true;
}

void CodeEditorComponent::setSelection (CodeDocument::Position newSelectionStart,
                                        CodeDocument::Position newSelectionEnd)
{
    if (selectionStart != newSelectionStart
        || selectionEnd != newSelectionEnd)
    {
        selectionStart = newSelectionStart;
        selectionEnd = newSelectionEnd;

        if (auto* handler = getAccessibilityHandler())
            handler->notifyAccessibilityEvent (AccessibilityEvent::textSelectionChanged);
    }
}

//==============================================================================
void CodeEditorComponent::addPopupMenuItems (PopupMenu& m, const MouseEvent*)
{
    m.addItem (StandardApplicationCommandIDs::cut,   TRANS ("Cut"), isHighlightActive() && ! readOnly);
    m.addItem (StandardApplicationCommandIDs::copy,  TRANS ("Copy"), ! getHighlightedRegion().isEmpty());
    m.addItem (StandardApplicationCommandIDs::paste, TRANS ("Paste"), ! readOnly);
    m.addItem (StandardApplicationCommandIDs::del,   TRANS ("Delete"), ! readOnly);
    m.addSeparator();
    m.addItem (StandardApplicationCommandIDs::selectAll, TRANS ("Select All"));
    m.addSeparator();
    m.addItem (StandardApplicationCommandIDs::undo,  TRANS ("Undo"), document.getUndoManager().canUndo());
    m.addItem (StandardApplicationCommandIDs::redo,  TRANS ("Redo"), document.getUndoManager().canRedo());
}

void CodeEditorComponent::performPopupMenuAction (const int menuItemID)
{
    performCommand (menuItemID);
}

static void codeEditorMenuCallback (int menuResult, CodeEditorComponent* editor)
{
    if (editor != nullptr && menuResult != 0)
        editor->performPopupMenuAction (menuResult);
}

//==============================================================================
void CodeEditorComponent::mouseDown (const MouseEvent& e)
{
    newTransaction();
    dragType = notDragging;

    if (e.mods.isPopupMenu())
    {
        setMouseCursor (MouseCursor::NormalCursor);

        if (getHighlightedRegion().isEmpty())
        {
            CodeDocument::Position start, end;
            document.findTokenContaining (getPositionAt (e.x, e.y), start, end);

            if (start.getPosition() < end.getPosition())
                selectRegion (start, end);
        }

        PopupMenu m;
        m.setLookAndFeel (&getLookAndFeel());
        addPopupMenuItems (m, &e);

        m.showMenuAsync (PopupMenu::Options().withTargetComponent (this).withMousePosition(),
                         ModalCallbackFunction::forComponent (codeEditorMenuCallback, this));
    }
    else
    {
        beginDragAutoRepeat (100);
        moveCaretTo (getPositionAt (e.x, e.y), e.mods.isShiftDown());
    }
}

void CodeEditorComponent::mouseDrag (const MouseEvent& e)
{
    if (! e.mods.isPopupMenu())
        moveCaretTo (getPositionAt (e.x, e.y), true);
}

void CodeEditorComponent::mouseUp (const MouseEvent&)
{
    newTransaction();
    beginDragAutoRepeat (0);
    dragType = notDragging;
    setMouseCursor (MouseCursor::IBeamCursor);
}

void CodeEditorComponent::mouseDoubleClick (const MouseEvent& e)
{
    CodeDocument::Position tokenStart (getPositionAt (e.x, e.y));
    CodeDocument::Position tokenEnd (tokenStart);

    if (e.getNumberOfClicks() > 2)
        document.findLineContaining (tokenStart, tokenStart, tokenEnd);
    else
        document.findTokenContaining (tokenStart, tokenStart, tokenEnd);

    selectRegion (tokenStart, tokenEnd);
    dragType = notDragging;
}

void CodeEditorComponent::mouseWheelMove (const MouseEvent& e, const MouseWheelDetails& wheel)
{
    if ((verticalScrollBar.isVisible() && ! approximatelyEqual (wheel.deltaY, 0.0f))
         || (horizontalScrollBar.isVisible() && ! approximatelyEqual (wheel.deltaX, 0.0f)))
    {
        {
            MouseWheelDetails w (wheel);
            w.deltaX = 0;
            verticalScrollBar.mouseWheelMove (e, w);
        }

        {
            MouseWheelDetails w (wheel);
            w.deltaY = 0;
            horizontalScrollBar.mouseWheelMove (e, w);
        }
    }
    else
    {
        Component::mouseWheelMove (e, wheel);
    }
}

//==============================================================================
void CodeEditorComponent::focusGained (FocusChangeType)     { updateCaretPosition(); }
void CodeEditorComponent::focusLost (FocusChangeType)       { updateCaretPosition(); }

//==============================================================================
void CodeEditorComponent::setTabSize (const int numSpaces, const bool insertSpaces)
{
    useSpacesForTabs = insertSpaces;

    if (spacesPerTab != numSpaces)
    {
        spacesPerTab = numSpaces;
        rebuildLineTokensAsync();
    }
}

String CodeEditorComponent::getTabString (const int numSpaces) const
{
    return String::repeatedString (useSpacesForTabs ? " " : "\t",
                                   useSpacesForTabs ? numSpaces
                                                    : (numSpaces / spacesPerTab));
}

int CodeEditorComponent::indexToColumn (int lineNum, int index) const noexcept
{
    auto line = document.getLine (lineNum);
    auto t = line.getCharPointer();
    int col = 0;

    const Array<AtomicGlyphRun>* runs = atomicGlyphRunsForLine (lineNum);
    int nextRunIdx = 0;

    int i = 0;
    while (i < index)
    {
        if (runs != nullptr && nextRunIdx < runs->size())
        {
            const auto& run = runs->getReference (nextRunIdx);

            if (i == run.charStartInLine)
            {
                // Index lands inside the atom → snap to atom start. Caret
                // rendering inside the atom is meaningless (widget overlay
                // covers it); collapsing to the atom's left edge gives a
                // consistent visual position.
                if (index < run.charEndInLine)
                    return col;

                // Index past the atom → jump in one step.
                col += run.displayWidthColumns;
                for (int k = run.charStartInLine; k < run.charEndInLine; ++k)
                    if (! t.isEmpty()) t.getAndAdvance();
                i = run.charEndInLine;
                ++nextRunIdx;
                continue;
            }

            // Defensive: caller advanced i past run start without us seeing
            // (shouldn't happen given monotone walk, but stale state in
            // pathological cases would deadlock the loop otherwise).
            if (i > run.charStartInLine)
            {
                ++nextRunIdx;
                continue;
            }
        }

        if (t.isEmpty())
        {
            jassertfalse;
            break;
        }

        if (t.getAndAdvance() != '\t')
            ++col;
        else
            col += getTabSize() - (col % getTabSize());

        ++i;
    }

    return col;
}

int CodeEditorComponent::columnToIndex (int lineNum, int column) const noexcept
{
    auto line = document.getLine (lineNum);
    auto t = line.getCharPointer();
    int i = 0, col = 0;

    const Array<AtomicGlyphRun>* runs = atomicGlyphRunsForLine (lineNum);
    int nextRunIdx = 0;

    while (! t.isEmpty())
    {
        // Atomic-run shortcut: if we're at a run start, decide whether the
        // requested column lands inside or past the atom's display width.
        // - Inside the atom (column < colAtRunEnd) → snap to run start.
        //   This is the key hit-test behaviour: clicks inside the widget
        //   land at the literal's first char, not somewhere mid-glyph.
        // - Past the atom → step over it (col += displayWidthColumns,
        //   i jumps to charEnd).
        if (runs != nullptr && nextRunIdx < runs->size())
        {
            const auto& run = runs->getReference (nextRunIdx);
            if (i == run.charStartInLine)
            {
                const int colAtRunEnd = col + run.displayWidthColumns;

                if (column < colAtRunEnd)
                    return i;

                col = colAtRunEnd;
                for (int k = run.charStartInLine; k < run.charEndInLine; ++k)
                    if (! t.isEmpty()) t.getAndAdvance();
                i = run.charEndInLine;
                ++nextRunIdx;

                if (col > column)
                    break;

                continue;
            }
        }

        if (t.getAndAdvance() != '\t')
            ++col;
        else
            col += getTabSize() - (col % getTabSize());

        if (col > column)
            break;

        ++i;
    }

    return i;
}

//==============================================================================
const Array<CodeEditorComponent::AtomicGlyphRun>*
CodeEditorComponent::atomicGlyphRunsForLine (int docLine) const noexcept
{
    if (atomicGlyphRunsByLine.size() == 0)
        return nullptr;

    if (! atomicGlyphRunsByLine.contains (docLine))
        return nullptr;

    // Mutable getReference is safe here: we just verified the entry exists,
    // so no insertion happens. Returning a pointer into the live container
    // is the only way to avoid a per-lookup Array copy on the hot paint path.
    return &atomicGlyphRunsByLine.getReference (docLine);
}

void CodeEditorComponent::setAtomicGlyphRuns (int docLine, const Array<AtomicGlyphRun>& runs)
{
    // Reject and skip overlapping or out-of-order entries — sort ascending,
    // then drop any whose charStart sits inside the previous run's range.
    Array<AtomicGlyphRun> sorted = runs;
    std::sort (sorted.begin(), sorted.end(),
               [] (const AtomicGlyphRun& a, const AtomicGlyphRun& b)
               { return a.charStartInLine < b.charStartInLine; });

    Array<AtomicGlyphRun> validated;
    int lastEnd = -1;
    for (const auto& r : sorted)
    {
        if (r.charStartInLine < lastEnd) continue;             // overlap → drop
        if (r.charEndInLine <= r.charStartInLine) continue;    // empty/inverted → drop
        if (r.displayWidthColumns < 0) continue;               // negative → drop
        validated.add (r);
        lastEnd = r.charEndInLine;
    }

    if (validated.isEmpty())
        atomicGlyphRunsByLine.remove (docLine);
    else
        atomicGlyphRunsByLine.set (docLine, validated);

    // Force per-line cached atomColumnRanges + wrapSegments to refresh.
    rebuildLineTokensAsync();
    repaint();
}

void CodeEditorComponent::clearAtomicGlyphRuns()
{
    if (atomicGlyphRunsByLine.size() == 0) return;
    atomicGlyphRunsByLine.clear();
    rebuildLineTokensAsync();
    repaint();
}

Array<CodeEditorComponent::AtomicGlyphRun>
CodeEditorComponent::getAtomicGlyphRuns (int docLine) const
{
    if (! atomicGlyphRunsByLine.contains (docLine))
        return {};

    return atomicGlyphRunsByLine.getReference (docLine);
}

bool CodeEditorComponent::hasAtomicGlyphRuns() const noexcept
{
    return atomicGlyphRunsByLine.size() > 0;
}

//==============================================================================
void CodeEditorComponent::setSoftWrapEnabled (bool shouldWrap)
{
    if (softWrapEnabled == shouldWrap)
        return;

    softWrapEnabled = shouldWrap;
    firstWrapRowOnLine = 0;
    invalidateWrapCache();
    horizontalScrollBar.setVisible (! softWrapEnabled);
    if (softWrapEnabled)
        xOffset = 0;
    resized();
    rebuildLineTokensAsync();
    updateScrollBars();
    updateCaretPosition();
}

void CodeEditorComponent::recomputeWrapColumns()
{
    auto visibleWidth = getWidth() - scrollbarThickness - getGutterSize();
    wrapColumns = jmax (1, (int) ((float) visibleWidth / charWidth));
}

void CodeEditorComponent::invalidateWrapCache()
{
    wrapRowCountCache.clearQuick();
}

int CodeEditorComponent::getNumWrapRowsForLine (int docLine) const
{
    if (! softWrapEnabled || wrapColumns <= 0)
        return 1;

    if (docLine < 0 || docLine >= document.getNumLines())
        return 1;

    if (wrapRowCountCache.size() != document.getNumLines())
    {
        wrapRowCountCache.resize (document.getNumLines());
        for (auto& v : wrapRowCountCache)
            v = -1;
    }

    if (wrapRowCountCache.getReference (docLine) >= 0)
        return wrapRowCountCache.getReference (docLine);

    // Compute by walking the line once.
    auto line = document.getLine (docLine);
    auto cp = line.getCharPointer();
    int totalCols = 0;
    while (! cp.isEmpty())
    {
        auto c = cp.getAndAdvance();
        if (c == '\r' || c == '\n') break;
        if (c == '\t') totalCols += spacesPerTab - (totalCols % spacesPerTab);
        else            ++totalCols;
    }

    int rows;
    if (totalCols <= wrapColumns)
        rows = 1;
    else
        rows = (totalCols + wrapColumns - 1) / wrapColumns; // upper bound; word-aware may produce fewer or equal

    // For accurate count, walk the segments. The estimate above is a UPPER BOUND
    // when we use word-break. Compute precisely:
    {
        // Re-walk to find word-break segments.
        cp = line.getCharPointer();
        String flat;
        flat.preallocateBytes ((size_t) totalCols);
        int colCursor = 0;
        while (! cp.isEmpty())
        {
            auto c = cp.getAndAdvance();
            if (c == '\r' || c == '\n') break;
            if (c == '\t')
            {
                int spaces = spacesPerTab - (colCursor % spacesPerTab);
                for (int k = 0; k < spaces; ++k) flat += ' ';
                colCursor += spaces;
            }
            else
            {
                flat += String::charToString (c);
                ++colCursor;
            }
        }

        const int len = flat.length();

        if (len == 0 || len <= wrapColumns)
        {
            rows = 1;
        }
        else
        {
            int count = 0;
            int segStart = 0;
            while (segStart < len)
            {
                int hardEnd = jmin (len, segStart + wrapColumns);
                if (hardEnd >= len) { ++count; break; }

                int breakAt = -1;
                auto fp = flat.getCharPointer() + segStart;
                for (int i = (hardEnd - segStart) - 1; i >= 0; --i)
                {
                    if (CharacterFunctions::isWhitespace (fp[i]))
                    {
                        breakAt = segStart + i + 1;
                        break;
                    }
                }
                if (breakAt <= segStart) breakAt = hardEnd;
                ++count;
                segStart = breakAt;
            }
            rows = jmax (1, count);
        }
    }

    wrapRowCountCache.getReference (docLine) = rows;
    return rows;
}

int CodeEditorComponent::getWrapRowForIndex (int docLine, int indexInLine) const
{
    if (! softWrapEnabled || wrapColumns <= 0)
        return 0;

    if (docLine < 0 || docLine >= document.getNumLines())
        return 0;

    const int targetCol = indexToColumn (docLine, indexInLine);

    // Walk the line in column space, replicating the wrap algorithm.
    auto line = document.getLine (docLine);
    String flat;
    auto cp = line.getCharPointer();
    int colCursor = 0;
    while (! cp.isEmpty())
    {
        auto c = cp.getAndAdvance();
        if (c == '\r' || c == '\n') break;
        if (c == '\t')
        {
            int spaces = spacesPerTab - (colCursor % spacesPerTab);
            for (int k = 0; k < spaces; ++k) flat += ' ';
            colCursor += spaces;
        }
        else
        {
            flat += String::charToString (c);
            ++colCursor;
        }
    }

    const int len = flat.length();
    if (len <= wrapColumns) return 0;

    int row = 0;
    int segStart = 0;
    while (segStart < len)
    {
        int hardEnd = jmin (len, segStart + wrapColumns);
        if (hardEnd >= len)
            return row;

        int breakAt = -1;
        auto fp = flat.getCharPointer() + segStart;
        for (int i = (hardEnd - segStart) - 1; i >= 0; --i)
        {
            if (CharacterFunctions::isWhitespace (fp[i]))
            {
                breakAt = segStart + i + 1;
                break;
            }
        }
        if (breakAt <= segStart) breakAt = hardEnd;

        if (targetCol < breakAt)
            return row;

        ++row;
        segStart = breakAt;
    }

    return row;
}

int CodeEditorComponent::getColumnInRowForIndex (int docLine, int indexInLine) const
{
    if (! softWrapEnabled || wrapColumns <= 0)
        return indexToColumn (docLine, indexInLine);

    const int targetCol = indexToColumn (docLine, indexInLine);
    const int row = getWrapRowForIndex (docLine, indexInLine);

    if (row == 0)
        return targetCol;

    // Recompute the row start column.
    auto line = document.getLine (docLine);
    String flat;
    auto cp = line.getCharPointer();
    int colCursor = 0;
    while (! cp.isEmpty())
    {
        auto c = cp.getAndAdvance();
        if (c == '\r' || c == '\n') break;
        if (c == '\t')
        {
            int spaces = spacesPerTab - (colCursor % spacesPerTab);
            for (int k = 0; k < spaces; ++k) flat += ' ';
            colCursor += spaces;
        }
        else
        {
            flat += String::charToString (c);
            ++colCursor;
        }
    }

    const int len = flat.length();
    int currentRow = 0;
    int segStart = 0;
    while (segStart < len && currentRow < row)
    {
        int hardEnd = jmin (len, segStart + wrapColumns);
        if (hardEnd >= len) break;

        int breakAt = -1;
        auto fp = flat.getCharPointer() + segStart;
        for (int i = (hardEnd - segStart) - 1; i >= 0; --i)
        {
            if (CharacterFunctions::isWhitespace (fp[i]))
            {
                breakAt = segStart + i + 1;
                break;
            }
        }
        if (breakAt <= segStart) breakAt = hardEnd;

        ++currentRow;
        segStart = breakAt;
    }

    return targetCol - segStart;
}

int CodeEditorComponent::getIndexForRowAndColumn (int docLine, int wrapRow, int columnInRow) const
{
    if (! softWrapEnabled || wrapColumns <= 0)
        return columnToIndex (docLine, columnInRow);

    if (docLine < 0 || docLine >= document.getNumLines())
        return columnToIndex (docLine, columnInRow);

    // Walk to find the column at the start of the requested wrap row.
    auto line = document.getLine (docLine);
    String flat;
    auto cp = line.getCharPointer();
    int colCursor = 0;
    while (! cp.isEmpty())
    {
        auto c = cp.getAndAdvance();
        if (c == '\r' || c == '\n') break;
        if (c == '\t')
        {
            int spaces = spacesPerTab - (colCursor % spacesPerTab);
            for (int k = 0; k < spaces; ++k) flat += ' ';
            colCursor += spaces;
        }
        else
        {
            flat += String::charToString (c);
            ++colCursor;
        }
    }

    const int len = flat.length();
    int currentRow = 0;
    int segStart = 0;
    int segEnd = len;

    while (segStart < len)
    {
        int hardEnd = jmin (len, segStart + wrapColumns);
        if (hardEnd >= len)
        {
            segEnd = len;
            if (currentRow == wrapRow) break;
            ++currentRow;
            break;
        }

        int breakAt = -1;
        auto fp = flat.getCharPointer() + segStart;
        for (int i = (hardEnd - segStart) - 1; i >= 0; --i)
        {
            if (CharacterFunctions::isWhitespace (fp[i]))
            {
                breakAt = segStart + i + 1;
                break;
            }
        }
        if (breakAt <= segStart) breakAt = hardEnd;

        segEnd = breakAt;
        if (currentRow == wrapRow) break;
        ++currentRow;
        segStart = breakAt;
    }

    const int targetCol = jlimit (segStart, segEnd, segStart + columnInRow);
    return columnToIndex (docLine, targetCol);
}

int CodeEditorComponent::countVisualRowsBefore (int docLineExclusive) const
{
    if (! softWrapEnabled)
        return docLineExclusive;

    int total = 0;
    for (int i = 0; i < docLineExclusive; ++i)
        total += getNumWrapRowsForLine (i);
    return total;
}

int CodeEditorComponent::totalVisualRows() const
{
    if (! softWrapEnabled)
        return document.getNumLines();

    int total = 0;
    for (int i = 0; i < document.getNumLines(); ++i)
        total += getNumWrapRowsForLine (i);
    return jmax (1, total);
}

int CodeEditorComponent::getVisualRowOffsetFromTop (int docLine, int wrapRow) const
{
    int rowsToTop = -firstWrapRowOnLine;
    for (int i = firstLineOnScreen; i < docLine; ++i)
        rowsToTop += getNumWrapRowsForLine (i);
    rowsToTop += wrapRow;
    return rowsToTop;
}

void CodeEditorComponent::resolveVisualRowToDocPos (int visualRowFromZero, int& outDocLine, int& outWrapRow) const
{
    int rowsLeft = jmax (0, visualRowFromZero);
    const int total = document.getNumLines();
    for (int i = 0; i < total; ++i)
    {
        const int rows = getNumWrapRowsForLine (i);
        if (rowsLeft < rows)
        {
            outDocLine = i;
            outWrapRow = rowsLeft;
            return;
        }
        rowsLeft -= rows;
    }
    outDocLine = jmax (0, total - 1);
    outWrapRow = jmax (0, getNumWrapRowsForLine (outDocLine) - 1);
}

//==============================================================================
void CodeEditorComponent::setFont (const Font& newFont)
{
    font = newFont;

    JUCE_BEGIN_IGNORE_DEPRECATION_WARNINGS
    charWidth = font.getStringWidthFloat ("0");
    JUCE_END_IGNORE_DEPRECATION_WARNINGS

    lineHeight = roundToInt (font.getHeight());
    resized();
}

void CodeEditorComponent::ColourScheme::set (const String& name, Colour colour)
{
    for (auto& tt : types)
    {
        if (tt.name == name)
        {
            tt.colour = colour;
            return;
        }
    }

    TokenType tt;
    tt.name = name;
    tt.colour = colour;
    types.add (tt);
}

void CodeEditorComponent::setColourScheme (const ColourScheme& scheme)
{
    colourScheme = scheme;
    repaint();
}

Colour CodeEditorComponent::getColourForTokenType (const int tokenType) const
{
    return isPositiveAndBelow (tokenType, colourScheme.types.size())
                ? colourScheme.types.getReference (tokenType).colour
                : findColour (CodeEditorComponent::defaultTextColourId);
}

void CodeEditorComponent::clearCachedIterators (const int firstLineToBeInvalid)
{
    int i;
    for (i = cachedIterators.size(); --i >= 0;)
        if (cachedIterators.getUnchecked (i).getLine() < firstLineToBeInvalid)
            break;

    cachedIterators.removeRange (jmax (0, i - 1), cachedIterators.size());
}

void CodeEditorComponent::updateCachedIterators (int maxLineNum)
{
    const int maxNumCachedPositions = 5000;
    const int linesBetweenCachedSources = jmax (10, document.getNumLines() / maxNumCachedPositions);

    if (cachedIterators.size() == 0)
        cachedIterators.add (CodeDocument::Iterator (document));

    if (codeTokeniser != nullptr)
    {
        for (;;)
        {
            const auto last = cachedIterators.getLast();

            if (last.getLine() >= maxLineNum)
                break;

            cachedIterators.add (CodeDocument::Iterator (last));
            auto& t = cachedIterators.getReference (cachedIterators.size() - 1);
            const int targetLine = jmin (maxLineNum, last.getLine() + linesBetweenCachedSources);

            for (;;)
            {
                codeTokeniser->readNextToken (t);

                if (t.getLine() >= targetLine)
                    break;

                if (t.isEOF())
                    return;
            }
        }
    }
}

void CodeEditorComponent::getIteratorForPosition (int position, CodeDocument::Iterator& source)
{
    if (codeTokeniser != nullptr)
    {
        for (int i = cachedIterators.size(); --i >= 0;)
        {
            auto& t = cachedIterators.getReference (i);

            if (t.getPosition() <= position)
            {
                source = t;
                break;
            }
        }

        while (source.getPosition() < position)
        {
            const CodeDocument::Iterator original (source);
            codeTokeniser->readNextToken (source);

            if (source.getPosition() > position || source.isEOF())
            {
                source = original;
                break;
            }
        }
    }
}

CodeEditorComponent::State::State (const CodeEditorComponent& editor)
    : lastTopLine (editor.getFirstLineOnScreen()),
      lastCaretPos (editor.getCaretPos().getPosition()),
      lastSelectionEnd (lastCaretPos)
{
    auto selection = editor.getHighlightedRegion();

    if (lastCaretPos == selection.getStart())
        lastSelectionEnd = selection.getEnd();
    else
        lastSelectionEnd = selection.getStart();
}

CodeEditorComponent::State::State (const State& other) noexcept
    : lastTopLine (other.lastTopLine),
      lastCaretPos (other.lastCaretPos),
      lastSelectionEnd (other.lastSelectionEnd)
{
}

void CodeEditorComponent::State::restoreState (CodeEditorComponent& editor) const
{
    editor.selectRegion (CodeDocument::Position (editor.getDocument(), lastSelectionEnd),
                         CodeDocument::Position (editor.getDocument(), lastCaretPos));

    if (lastTopLine > 0 && lastTopLine < editor.getDocument().getNumLines())
        editor.scrollToLine (lastTopLine);
}

CodeEditorComponent::State::State (const String& s)
{
    auto tokens = StringArray::fromTokens (s, ":", {});

    lastTopLine      = tokens[0].getIntValue();
    lastCaretPos     = tokens[1].getIntValue();
    lastSelectionEnd = tokens[2].getIntValue();
}

String CodeEditorComponent::State::toString() const
{
    return String (lastTopLine) + ":" + String (lastCaretPos) + ":" + String (lastSelectionEnd);
}

//==============================================================================
std::unique_ptr<AccessibilityHandler> CodeEditorComponent::createAccessibilityHandler()
{
    return std::make_unique<CodeEditorAccessibilityHandler> (*this);
}

} // namespace juce
