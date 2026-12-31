#include "Digit.h"

enum { sA, sB, sC, sD, sE, sF, sG };

static const int panelMaxX = 63;
static const int panelMaxY = 31;

static const byte digitBits[10] = {
  B11111100, // 0
  B01100000, // 1
  B11011010, // 2
  B11110010, // 3
  B01100110, // 4
  B10110110, // 5
  B10111110, // 6
  B11100000, // 7
  B11111110, // 8
  B11110110  // 9
};

Digit::Digit(PxMATRIX* d, byte value, int16_t xo, int16_t yo, uint16_t color,
             uint8_t segW, uint8_t segH)
  : _display(d),
    _oldvalue(value),
    _value(value),
    _morphcnt(segW + 2),
    _color(color),
    _xOffset(xo),
    _yOffset(yo),
    _segW(segW),
    _segH(segH),
    _gridW(segW + 2),
    _gridH(segH * 2 + 3),
    _morphStyle(MORPH_SLIDE),
    _bold(false),
    _blank(false) {
  if (_gridW > MAX_GRID_W) _gridW = MAX_GRID_W;
  if (_gridH > MAX_GRID_H) _gridH = MAX_GRID_H;
  clearGrid(_grid);
  clearGrid(_srcGrid);
  clearGrid(_dstGrid);
}

void Digit::clearGrid(uint16_t* g) {
  memset(g, 0, sizeof(uint16_t) * MAX_GRID_H);
}

void Digit::setGridPixel(uint16_t* g, int x, int y, bool on) {
  if (x < 0 || x >= _gridW || y < 0 || y >= _gridH) return;
  if (on) {
    g[y] |= (uint16_t)(1u << x);
  } else {
    g[y] &= (uint16_t)~(1u << x);
  }
}

void Digit::setGridLine(uint16_t* g, int x1, int y1, int x2, int y2, bool on) {
  int dx = (x2 > x1) ? 1 : (x2 < x1 ? -1 : 0);
  int dy = (y2 > y1) ? 1 : (y2 < y1 ? -1 : 0);
  int x = x1;
  int y = y1;
  while (true) {
    setGridPixel(g, x, y, on);
    if (x == x2 && y == y2) break;
    x += dx;
    y += dy;
  }
}

void Digit::drawSegToGrid(uint16_t* g, byte seg) {
  switch (seg) {
    case sA: setGridLine(g, 1, _segH * 2 + 2, _segW, _segH * 2 + 2, true); break;
    case sB: setGridLine(g, _segW + 1, _segH * 2 + 1, _segW + 1, _segH + 2, true); break;
    case sC: setGridLine(g, _segW + 1, 1, _segW + 1, _segH, true); break;
    case sD: setGridLine(g, 1, 0, _segW, 0, true); break;
    case sE: setGridLine(g, 0, 1, 0, _segH, true); break;
    case sF: setGridLine(g, 0, _segH * 2 + 1, 0, _segH + 2, true); break;
    case sG: setGridLine(g, 1, _segH + 1, _segW, _segH + 1, true); break;
  }
}

void Digit::drawSegPartial(uint16_t* g, byte seg, int count, bool fromEnd) {
  if (count <= 0) return;
  int len = (seg == sA || seg == sD || seg == sG) ? _segW : _segH;
  if (count > len) count = len;

  int x1 = 0, y1 = 0, dx = 0, dy = 0;
  switch (seg) {
    case sA: x1 = 1;           y1 = _segH * 2 + 2; dx = 1; dy = 0;  break;
    case sB: x1 = _segW + 1;   y1 = _segH * 2 + 1; dx = 0; dy = -1; break;
    case sC: x1 = _segW + 1;   y1 = _segH;         dx = 0; dy = -1; break;
    case sD: x1 = 1;           y1 = 0;             dx = 1; dy = 0;  break;
    case sE: x1 = 0;           y1 = _segH;         dx = 0; dy = -1; break;
    case sF: x1 = 0;           y1 = _segH * 2 + 1; dx = 0; dy = -1; break;
    case sG: x1 = 1;           y1 = _segH + 1;     dx = 1; dy = 0;  break;
    default: return;
  }

  int startIdx = fromEnd ? (len - count) : 0;
  for (int i = 0; i < count; i++) {
    int p = startIdx + i;
    setGridPixel(g, x1 + dx * p, y1 + dy * p, true);
  }
}

void Digit::loadDigitToGrid(uint16_t* g, byte value) {
  clearGrid(g);
  if (value > 9) return;
  byte pattern = digitBits[value];
  if (bitRead(pattern, 7)) drawSegToGrid(g, sA);
  if (bitRead(pattern, 6)) drawSegToGrid(g, sB);
  if (bitRead(pattern, 5)) drawSegToGrid(g, sC);
  if (bitRead(pattern, 4)) drawSegToGrid(g, sD);
  if (bitRead(pattern, 3)) drawSegToGrid(g, sE);
  if (bitRead(pattern, 2)) drawSegToGrid(g, sF);
  if (bitRead(pattern, 1)) drawSegToGrid(g, sG);
}

void Digit::render() {
  uint16_t out[MAX_GRID_H];

  if (_blank) {
    memset(out, 0, sizeof(out));
  } else if (_bold) {
    memset(out, 0, sizeof(out));
    for (int y = 0; y < _gridH; y++) {
      uint16_t row = _grid[y];
      if (!row) continue;

      if (y == 0 || y == _segH + 1 || y == _segH * 2 + 2) {
        // Horizontal segment rows: thicken inward vertically
        out[y] |= row;
        int ny = (y == 0) ? 1 : (y - 1);
        out[ny] |= row;
      } else {
        // Vertical segment rows: thicken inward horizontally
        for (int x = 0; x < _gridW; x++) {
          if (row & (1u << x)) {
            out[y] |= (uint16_t)(1u << x);
            int nx = (x < _gridW - 1) ? (x + 1) : (x - 1);
            out[y] |= (uint16_t)(1u << nx);
          }
        }
      }
    }
  } else {
    memcpy(out, _grid, sizeof(out));
  }

  for (int y = 0; y < _gridH; y++) {
    int py = panelMaxY - (y + _yOffset);
    if (py < 0 || py > panelMaxY) continue;
    uint16_t row = out[y];
    for (int x = 0; x < _gridW; x++) {
      int px = _xOffset + x;
      if (px < 0 || px > panelMaxX) continue;
      _display->drawPixel(px, py, (row & (1u << x)) ? _color : 0);
    }
  }
}

void Digit::Draw(byte value) {
  if (value > 9) return;
  _blank = false;
  loadDigitToGrid(_grid, value);
  _value = value;
  _oldvalue = value;
  _morphcnt = 255;
  render();
}

void Digit::Redraw() {
  render();
}

void Digit::SetColor(uint16_t color) {
  _color = color;
}

void Digit::SetBold(bool bold) {
  _bold = bold;
}

void Digit::SetBlank(bool blank) {
  if (_blank == blank && blank) return;
  _blank = blank;
  if (blank) {
    clearGrid(_grid);
    _oldvalue = _value;
    _morphcnt = 255;
    render();
  }
}

void Digit::SetMorphStyle(uint8_t style) {
  if (style > MORPH_NONE) style = MORPH_SLIDE;
  if (_morphStyle != style) {
    _morphStyle = style;
    // Finish any in-progress morph cleanly when switching animation modes
    if (!_blank && _oldvalue != _value) {
      Draw(_value);
    }
  }
}

void Digit::SetGeometry(uint8_t segW, uint8_t segH, int16_t xo, int16_t yo) {
  _segW = segW;
  _segH = segH;
  _gridW = segW + 2;
  _gridH = segH * 2 + 3;
  if (_gridW > MAX_GRID_W) _gridW = MAX_GRID_W;
  if (_gridH > MAX_GRID_H) _gridH = MAX_GRID_H;
  _xOffset = xo;
  _yOffset = yo;
  if (!_blank) {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
    _morphcnt = 255;
  } else {
    clearGrid(_grid);
  }
}

void Digit::SetOffset(int16_t xo, int16_t yo) {
  _xOffset = xo;
  _yOffset = yo;
}

void Digit::DrawColon(uint16_t c) {
  if (_segW <= 6) {
    _display->fillRect(_xOffset - 3, panelMaxY - ((_segH - 1) + _yOffset), 2, 2, c);
    _display->fillRect(_xOffset - 3, panelMaxY - ((_segH + 4) + _yOffset), 2, 2, c);
  } else {
    _display->fillRect(_xOffset - 4, panelMaxY - ((_segH - 2) + _yOffset), 2, 3, c);
    _display->fillRect(_xOffset - 4, panelMaxY - ((_segH + 6) + _yOffset), 2, 3, c);
  }
}

bool Digit::canSlideMorph(byte fromVal, byte toVal) const {
  if (toVal == fromVal + 1) return true;
  if (toVal == 0 && (fromVal == 1 || fromVal == 2 || fromVal == 3 || fromVal == 5 || fromVal == 9)) {
    return true;
  }
  return false;
}

void Digit::SetValue(byte value) {
  if (value > 9) return;

  if (_blank) {
    Draw(value);
    return;
  }

  if (value == _value) return;

  if (_morphStyle == MORPH_NONE) {
    Draw(value);
    return;
  }

  // Finish any in-progress morph cleanly before starting a new one
  if (_oldvalue != _value) {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }

  if (_morphStyle == MORPH_SLIDE) {
    if (!canSlideMorph(_oldvalue, value)) {
      Draw(value);
      return;
    }
  } else {
    memcpy(_srcGrid, _grid, sizeof(_srcGrid));
    loadDigitToGrid(_dstGrid, value);
  }

  _value = value;
  _morphcnt = 0;
}

void Digit::TriggerPreviewMorph() {
  if (_blank || _morphStyle == MORPH_NONE) return;
  byte target = _value;
  byte prevVal = (target == 0) ? 9 : (target - 1);
  loadDigitToGrid(_grid, prevVal);
  _oldvalue = prevVal;
  _value = prevVal;
  SetValue(target);
}

// --- Classic HariFun 7-Segment Slide Morphs ---
void Digit::Morph2() {
  if (_morphcnt <= _segW) {
    int i = _morphcnt;
    if (i < _segW) {
      setGridPixel(_grid, _segW - i, _segH * 2 + 2, true);
      setGridPixel(_grid, _segW - i, _segH + 1, true);
      setGridPixel(_grid, _segW - i, 0, true);
    }
    setGridLine(_grid, _segW + 1 - i, 1, _segW + 1 - i, _segH, false);
    setGridLine(_grid, _segW - i, 1, _segW - i, _segH, true);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph3() {
  if (_morphcnt <= _segW) {
    int i = _morphcnt;
    setGridLine(_grid, i, 1, i, _segH, false);
    setGridLine(_grid, 1 + i, 1, 1 + i, _segH, true);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph4() {
  if (_morphcnt < _segW) {
    int i = _morphcnt;
    setGridPixel(_grid, _segW - i, _segH * 2 + 2, false);
    setGridPixel(_grid, 0, _segH * 2 + 1 - i, true);
    setGridPixel(_grid, 1 + i, 0, false);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph5() {
  if (_morphcnt < _segW) {
    int i = _morphcnt;
    setGridPixel(_grid, _segW + 1, _segH + 2 + i, false);
    setGridPixel(_grid, _segW - i, _segH * 2 + 2, true);
    setGridPixel(_grid, _segW - i, 0, true);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph6() {
  if (_morphcnt <= _segW) {
    int i = _morphcnt;
    setGridLine(_grid, _segW - i, 1, _segW - i, _segH, true);
    if (i > 0) setGridLine(_grid, _segW - i + 1, 1, _segW - i + 1, _segH, false);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph7() {
  if (_morphcnt <= _segW + 1) {
    int i = _morphcnt;
    setGridLine(_grid, i - 1, 1, i - 1, _segH, false);
    setGridLine(_grid, i, 1, i, _segH, true);
    setGridLine(_grid, i - 1, _segH * 2 + 1, i - 1, _segH + 2, false);
    setGridLine(_grid, i, _segH * 2 + 1, i, _segH + 2, true);
    setGridPixel(_grid, 1 + i, 0, false);
    setGridPixel(_grid, 1 + i, _segH + 1, false);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph8() {
  if (_morphcnt <= _segW) {
    int i = _morphcnt;
    setGridLine(_grid, _segW - i, _segH * 2 + 1, _segW - i, _segH + 2, true);
    if (i > 0) setGridLine(_grid, _segW - i + 1, _segH * 2 + 1, _segW - i + 1, _segH + 2, false);
    setGridLine(_grid, _segW - i, 1, _segW - i, _segH, true);
    if (i > 0) setGridLine(_grid, _segW - i + 1, 1, _segW - i + 1, _segH, false);
    if (i < _segW) {
      setGridPixel(_grid, _segW - i, 0, true);
      setGridPixel(_grid, _segW - i, _segH + 1, true);
    }
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph9() {
  if (_morphcnt <= _segW + 1) {
    int i = _morphcnt;
    setGridLine(_grid, i - 1, 1, i - 1, _segH, false);
    setGridLine(_grid, i, 1, i, _segH, true);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph0() {
  if (_morphcnt <= _segW) {
    int i = _morphcnt;
    if (_oldvalue == 1) {
      setGridLine(_grid, _segW - i, _segH * 2 + 1, _segW - i, _segH + 2, true);
      if (i > 0) setGridLine(_grid, _segW - i + 1, _segH * 2 + 1, _segW - i + 1, _segH + 2, false);
      setGridLine(_grid, _segW - i, 1, _segW - i, _segH, true);
      if (i > 0) setGridLine(_grid, _segW - i + 1, 1, _segW - i + 1, _segH, false);
      if (i < _segW) {
        setGridPixel(_grid, _segW - i, _segH * 2 + 2, true);
        setGridPixel(_grid, _segW - i, 0, true);
      }
    } else if (_oldvalue == 2) {
      setGridLine(_grid, _segW - i, _segH * 2 + 1, _segW - i, _segH + 2, true);
      if (i > 0) setGridLine(_grid, _segW - i + 1, _segH * 2 + 1, _segW - i + 1, _segH + 2, false);
      setGridPixel(_grid, 1 + i, _segH + 1, false);
      if (i < _segW) setGridPixel(_grid, _segW + 1, _segH + 1 - i, true);
    } else if (_oldvalue == 3) {
      setGridLine(_grid, _segW - i, _segH * 2 + 1, _segW - i, _segH + 2, true);
      if (i > 0) setGridLine(_grid, _segW - i + 1, _segH * 2 + 1, _segW - i + 1, _segH + 2, false);
      setGridLine(_grid, _segW - i, 1, _segW - i, _segH, true);
      if (i > 0) setGridLine(_grid, _segW - i + 1, 1, _segW - i + 1, _segH, false);
      setGridPixel(_grid, _segW - i, _segH + 1, false);
    } else if (_oldvalue == 5) {
      if (i < _segW) {
        if (i > 0) setGridLine(_grid, 1 + i, _segH * 2 + 1, 1 + i, _segH + 2, false);
        setGridLine(_grid, 2 + i, _segH * 2 + 1, 2 + i, _segH + 2, true);
        setGridPixel(_grid, _segW - i, _segH + 1, false);
        setGridPixel(_grid, 0, _segH - i, true);
      }
    } else if (_oldvalue == 9) {
      if (i < _segW) {
        setGridPixel(_grid, _segW - i, _segH + 1, false);
        setGridPixel(_grid, 0, _segH - i, true);
      }
    }
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::Morph1() {
  if (_morphcnt <= _segW + 1) {
    int i = _morphcnt;
    setGridLine(_grid, i - 1, 1, i - 1, _segH, false);
    setGridLine(_grid, i, 1, i, _segH, true);
    setGridLine(_grid, i - 1, _segH * 2 + 1, i - 1, _segH + 2, false);
    setGridLine(_grid, i, _segH * 2 + 1, i, _segH + 2, true);
    setGridPixel(_grid, 1 + i, _segH * 2 + 2, false);
    setGridPixel(_grid, 1 + i, 0, false);
    setGridPixel(_grid, 1 + i, _segH + 1, false);
    _morphcnt++;
  } else {
    loadDigitToGrid(_grid, _value);
    _oldvalue = _value;
  }
}

void Digit::MorphSlide() {
  switch (_value) {
    case 0: Morph0(); break;
    case 1: Morph1(); break;
    case 2: Morph2(); break;
    case 3: Morph3(); break;
    case 4: Morph4(); break;
    case 5: Morph5(); break;
    case 6: Morph6(); break;
    case 7: Morph7(); break;
    case 8: Morph8(); break;
    case 9: Morph9(); break;
  }
}

// --- Vertical Odometer / Drum Scroll (Up or Down) ---
void Digit::MorphScroll(bool pushDown) {
  int stride = (_gridH > 16) ? 2 : 1;
  int shift = (_morphcnt + 1) * stride;
  int total = _gridH + 1;

  if (shift < total) {
    clearGrid(_grid);
    for (int y = 0; y < _gridH; y++) {
      if (!pushDown) {
        // Push up: old exits top, new enters from bottom (y == shift - 1 is blank gap)
        if (y >= shift) {
          _grid[y] = _srcGrid[y - shift];
        } else if (y < shift - 1) {
          int dstY = _gridH - (shift - 1 - y);
          if (dstY >= 0 && dstY < _gridH) {
            _grid[y] = _dstGrid[dstY];
          }
        }
      } else {
        // Push down: old exits bottom, new enters from top (y == _gridH - shift is blank gap)
        int gapY = _gridH - shift;
        if (y < gapY) {
          int srcY = y + shift;
          if (srcY >= 0 && srcY < _gridH) {
            _grid[y] = _srcGrid[srcY];
          }
        } else if (y > gapY) {
          int dstY = y - gapY - 1;
          if (dstY >= 0 && dstY < _gridH) {
            _grid[y] = _dstGrid[dstY];
          }
        }
      }
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

// --- Segment Trace (Retract & Draw along 7-segment bars) ---
void Digit::MorphTrace() {
  int totalSteps = (_segW > _segH) ? _segW : _segH;
  if (_morphcnt < totalSteps - 1) {
    int step = _morphcnt + 1;
    clearGrid(_grid);
    byte oldBits = digitBits[_oldvalue];
    byte newBits = digitBits[_value];

    for (byte seg = 0; seg < 7; seg++) {
      bool wasOn = bitRead(oldBits, 7 - seg);
      bool nowOn = bitRead(newBits, 7 - seg);
      if (wasOn && nowOn) {
        drawSegToGrid(_grid, seg);
      } else if (wasOn && !nowOn) {
        drawSegPartial(_grid, seg, totalSteps - step, true);
      } else if (!wasOn && nowOn) {
        drawSegPartial(_grid, seg, step, false);
      }
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

// --- Anchored Pixel Drop (Shared pixels locked, diff pixels fall/drop) ---
void Digit::MorphDrop() {
  int stride = (_gridH > 16) ? 2 : 1;
  int shift = (_morphcnt + 1) * stride;
  int total = _gridH;

  if (shift < total) {
    clearGrid(_grid);
    for (int y = 0; y < _gridH; y++) {
      // Keep shared pixels rock-steady
      uint16_t row = _srcGrid[y] & _dstGrid[y];

      // Departing pixels fall downward (toward y = 0)
      int srcY = y + shift;
      if (srcY < _gridH) {
        row |= (_srcGrid[srcY] & ~_dstGrid[srcY]);
      }

      // Arriving pixels drop in from above toward their final y
      int dstY = y - (total - shift);
      if (dstY >= 0 && dstY < _gridH) {
        row |= (_dstGrid[dstY] & ~_srcGrid[dstY]);
      }

      _grid[y] = row;
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

// --- Pixel Dissolve ---
void Digit::MorphDissolve() {
  const int totalSteps = 8;
  if (_morphcnt < totalSteps) {
    int step = _morphcnt + 1;
    for (int y = 0; y < _gridH; y++) {
      uint16_t row = 0;
      for (int x = 0; x < _gridW; x++) {
        uint8_t h = (uint8_t)((x * 73 + y * 151 + _value * 37) & 0x07);
        bool on = (h < step) ? ((_dstGrid[y] >> x) & 1u) : ((_srcGrid[y] >> x) & 1u);
        if (on) row |= (uint16_t)(1u << x);
      }
      _grid[y] = row;
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

// --- Left-to-Right Curtain Wipe ---
void Digit::MorphWipe() {
  int totalSteps = _gridW + 1;
  if (_morphcnt < totalSteps) {
    int col = _morphcnt;
    for (int y = 0; y < _gridH; y++) {
      uint16_t row = 0;
      for (int x = 0; x < _gridW; x++) {
        bool on = false;
        if (x < col) {
          on = (_dstGrid[y] >> x) & 1u;
        } else if (x > col) {
          on = (_srcGrid[y] >> x) & 1u;
        }
        // x == col stays dark as wipe curtain edge
        if (on) row |= (uint16_t)(1u << x);
      }
      _grid[y] = row;
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

// --- Horizontal Card Spin ---
void Digit::MorphSpin() {
  // 8 steps: shrink src (75%, 50%, 25%), edge-on (0%), expand dst (25%, 50%, 75%), full dst
  static const uint8_t scalePct[7] = { 75, 50, 25, 0, 25, 50, 75 };
  if (_morphcnt < 7) {
    uint8_t pct = scalePct[_morphcnt];
    const uint16_t* src = (_morphcnt < 3) ? _srcGrid : _dstGrid;
    clearGrid(_grid);

    if (pct > 0) {
      int newW = (_gridW * pct + 50) / 100;
      if (newW < 2) newW = 2;
      int left = (_gridW - newW) / 2;
      for (int y = 0; y < _gridH; y++) {
        uint16_t srow = src[y];
        if (!srow) continue;
        uint16_t drow = 0;
        for (int dx = 0; dx < newW; dx++) {
          int sx = (dx * _gridW) / newW;
          if ((srow >> sx) & 1u) {
            drow |= (uint16_t)(1u << (left + dx));
          }
        }
        _grid[y] = drow;
      }
    }
    _morphcnt++;
  } else {
    memcpy(_grid, _dstGrid, sizeof(_grid));
    _oldvalue = _value;
  }
}

void Digit::Morph() {
  if (_blank || _value == _oldvalue) return;
  switch (_morphStyle) {
    case MORPH_SLIDE:       MorphSlide(); break;
    case MORPH_SCROLL:      MorphScroll(false); break;
    case MORPH_SCROLL_DOWN: MorphScroll(true); break;
    case MORPH_TRACE:     MorphTrace(); break;
    case MORPH_DROP:      MorphDrop(); break;
    case MORPH_DISSOLVE:  MorphDissolve(); break;
    case MORPH_WIPE:      MorphWipe(); break;
    case MORPH_SPIN:      MorphSpin(); break;
    case MORPH_NONE:
    default:
      loadDigitToGrid(_grid, _value);
      _oldvalue = _value;
      break;
  }
  render();
}
