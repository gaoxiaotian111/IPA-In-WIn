// Call the real BackBoardServices client and read the GS values it installs.
// ABI: 21D61 BKSDisplayServicesStart (0x18fe7a3cc), GSMainScreenPointSize
// (0x1cb393ff0), GSMainScreenPixelSize (0x1cb393d60).
#include <CoreGraphics/CGGeometry.h>
#include <stdint.h>
#include <stdio.h>
extern uint8_t BKSDisplayServicesStart(void);
extern CGSize GSMainScreenPointSize(void);
extern CGSize GSMainScreenPixelSize(void);

int main(void) {
    if (!BKSDisplayServicesStart()) return 1;
    CGSize points = GSMainScreenPointSize(), pixels = GSMainScreenPixelSize();
    printf("GraphicsServices points %.0fx%.0f pixels %.0fx%.0f\n",
           points.width, points.height, pixels.width, pixels.height);
    return points.width <= 0 || points.height <= 0;
}
