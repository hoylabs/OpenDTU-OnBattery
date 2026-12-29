#include <cassert>
#include <iostream>
#include <vector>

#include <battery/jkbms/SerialMessage.h>

using namespace Batteries::JkBms;
using DP = Batteries::JkBms::DataPointLabel;

using Bytes = std::vector<uint8_t>;

// writes the frame checksum into the last two bytes
static void seal(Bytes& f)
{
    uint16_t sum = 0;
    for (size_t i = 0; i + 4 < f.size(); ++i) { sum += f[i]; }
    f[f.size() - 2] = sum >> 8;
    f[f.size() - 1] = sum & 0xff;
}

// builds a response frame around the given variable fields
static Bytes frame(Bytes const& fields)
{
    Bytes f { 0x4e, 0x57, 0, 0, 0, 0, 0, 0, 0x06, 0, 0x01 };
    f.insert(f.end(), fields.begin(), fields.end());
    f.insert(f.end(), { 0, 0, 0, 1, 0x68, 0, 0, 0, 0 });
    uint16_t len = f.size() - 2;
    f[2] = len >> 8;
    f[3] = len & 0xff;
    seal(f);
    return f;
}

void testValidFrame()
{
    std::cout << "Testing: valid frame is decoded" << std::endl;
    // two cells (3300 mV, 3350 mV) and a BMS temperature of 25 degrees
    SerialResponse r(frame({ 0x79, 6, 1, 0x0c, 0xe4, 2, 0x0d, 0x16, 0x80, 0x00, 25 }), 1);
    auto cells = r.getDataPoints().get<DP::CellsMilliVolt>();
    assert(cells && cells->size() == 2 && cells->at(1) == 3300 && cells->at(2) == 3350);
    assert(r.getDataPoints().get<DP::BmsTempCelsius>() == 25);
}

void testTooShortFrame()
{
    std::cout << "Testing: frame shorter than header plus trailer is rejected" << std::endl;
    // start marker, length 7, end marker and a matching checksum
    Bytes f { 0x4e, 0x57, 0x00, 0x07, 0x68, 0, 0, 0, 0 };
    seal(f);
    SerialResponse r(Bytes(f), 1);
    assert(!r.isValid());
}

void testCellFieldLongerThanFrame()
{
    std::cout << "Testing: cell count beyond the end of the frame" << std::endl;
    // announces 85 cells but carries one
    SerialResponse r(frame({ 0x79, 0xff, 1, 0x0c, 0xe4 }), 1);
    auto cells = r.getDataPoints().get<DP::CellsMilliVolt>();
    assert(cells && cells->size() == 1 && cells->at(1) == 3300);
}

void testImplausibleTemperatures()
{
    std::cout << "Testing: temperatures outside -40..100 degrees are dropped" << std::endl;
    // 280 decodes to -180 degrees, 141 to -41 degrees
    SerialResponse r(frame({ 0x80, 0x01, 0x18, 0x81, 0x00, 141, 0x82, 0x00, 140 }), 1);
    assert(!r.getDataPoints().get<DP::BmsTempCelsius>());
    assert(!r.getDataPoints().get<DP::BatteryTempOneCelsius>());
    assert(r.getDataPoints().get<DP::BatteryTempTwoCelsius>() == -40);
}

int main()
{
    testValidFrame();
    testTooShortFrame();
    testCellFieldLongerThanFrame();
    testImplausibleTemperatures();
    std::cout << "All JK BMS serial message tests passed" << std::endl;
    return 0;
}
