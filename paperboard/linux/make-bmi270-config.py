#!/usr/bin/env python3
"""make-bmi270-config.py path/to/bmi270.c

Writes bmi270_config.h next to this script from Bosch's driver source
(https://github.com/boschsensortec/BMI270_SensorAPI, BSD-3-Clause): the 8 KB
configuration the BMI270 motion sensor needs loaded before it gives readings.
The firmware build picks the header up if it is there.
"""
import pathlib
import re
import sys

source = pathlib.Path(sys.argv[1]).read_text()
match = re.search(r'bmi270_config_file\[\]\s*=\s*\{(.*?)\}\s*;', source, re.S)
if not match:
    sys.exit('no bmi270_config_file array in ' + sys.argv[1])
body = re.sub(r'/\*.*?\*/|//[^\n]*', '', match.group(1), flags=re.S)
data = [int(v, 0) for v in re.findall(r'0[xX][0-9a-fA-F]+|\d+', body)]
if len(data) != 8192 or max(data) > 255:
    sys.exit('expected 8192 bytes, found %d' % len(data))
# The licence is the comment at the top of Bosch's file.
licence = re.match(r'\s*(/\*\*?.*?\*/)', source, re.S)
rows = ['    ' + ' '.join('0x%02x,' % v for v in data[i:i + 16]) for i in range(0, len(data), 16)]
out = pathlib.Path(__file__).with_name('bmi270_config.h')
out.write_text(
    '// BMI270 configuration file, taken from bmi270.c of Bosch Sensortec\'s BMI270_SensorAPI\n'
    '// by make-bmi270-config.py. Its licence:\n'
    + (licence.group(1) if licence else '// (see the BMI270_SensorAPI repository)') +
    '\nstatic const uint8_t bmi270_config_file[8192] = {\n' + '\n'.join(rows) + '\n};\n')
print('wrote', out)
