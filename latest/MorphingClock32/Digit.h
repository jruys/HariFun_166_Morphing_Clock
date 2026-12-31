#ifndef DIGIT_H
#define DIGIT_H

#include <Arduino.h>
#ifdef ESP32
  #if __has_include("soc/gpio_struct.h")
    #include "soc/gpio_struct.h"
  #endif
  #if __has_include("hal/gpio_ll.h")
    #include "hal/gpio_ll.h"
  #endif
#endif
#include <PxMatrix.h>

enum MorphStyle : uint8_t {
  MORPH_SLIDE = 0,       // Classic HariFun 7-segment slide
  MORPH_SCROLL = 1,      // Vertical Scroll (Up)
  MORPH_SCROLL_DOWN = 2, // Vertical Scroll (Down)
  MORPH_TRACE = 3,       // Segment Trace (retract & draw along bars)
  MORPH_DROP = 4,        // Anchored Pixel Drop (gravity)
  MORPH_DISSOLVE = 5,    // Pixel dissolve
  MORPH_WIPE = 6,        // Left-to-right curtain wipe
  MORPH_SPIN = 7,        // Horizontal card spin
  MORPH_NONE = 8         // Instant cut
};

class Digit {
  public:
    Digit(PxMATRIX* d, byte value, int16_t xo, int16_t yo, uint16_t color,
          uint8_t segW = 6, uint8_t segH = 6);

    void Draw(byte value);
    void Morph();
    void Redraw();
    void SetValue(byte value);
    void TriggerPreviewMorph();
    void SetColor(uint16_t color);
    void SetBold(bool bold);
    void SetBlank(bool blank);
    void SetMorphStyle(uint8_t style);
    void SetGeometry(uint8_t segW, uint8_t segH, int16_t xo, int16_t yo);
    void SetOffset(int16_t xo, int16_t yo);
    void DrawColon(uint16_t c);

  private:
    static const uint8_t MAX_GRID_W = 12;
    static const uint8_t MAX_GRID_H = 23;

    PxMATRIX* _display;
    byte _oldvalue;
    byte _value;
    byte _morphcnt;
    uint16_t _color;
    int16_t _xOffset;
    int16_t _yOffset;
    uint8_t _segW;
    uint8_t _segH;
    uint8_t _gridW;
    uint8_t _gridH;
    uint8_t _morphStyle;
    bool _bold;
    bool _blank;

    uint16_t _grid[MAX_GRID_H];
    uint16_t _srcGrid[MAX_GRID_H];
    uint16_t _dstGrid[MAX_GRID_H];

    void clearGrid(uint16_t* g);
    void setGridPixel(uint16_t* g, int x, int y, bool on);
    void setGridLine(uint16_t* g, int x1, int y1, int x2, int y2, bool on);
    void drawSegToGrid(uint16_t* g, byte seg);
    void drawSegPartial(uint16_t* g, byte seg, int count, bool fromEnd);
    void loadDigitToGrid(uint16_t* g, byte value);
    void render();

    bool canSlideMorph(byte fromVal, byte toVal) const;
    void MorphSlide();
    void MorphScroll(bool pushDown);
    void MorphTrace();
    void MorphDrop();
    void MorphDissolve();
    void MorphWipe();
    void MorphSpin();

    void Morph0();
    void Morph1();
    void Morph2();
    void Morph3();
    void Morph4();
    void Morph5();
    void Morph6();
    void Morph7();
    void Morph8();
    void Morph9();
};

#endif // DIGIT_H
