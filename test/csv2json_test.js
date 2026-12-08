#!/usr/bin/env node
/*
 * csv2json_test — assertions for the JS reader.
 *
 * IT HAD NONE UNTIL 2026-12-07. `make csv2json-test` ran the CLI and printed its output, and
 * nothing read the output — so the reader's half of every record codec was exercised without ever
 * being checked. That is how a project came to spell a station id in a base nothing else in it
 * uses (iotdata I.13): the C encoder, the C decoder and this reader all agreed on decimal, which a
 * round trip can never catch, because a round trip passes for any base the two halves share.
 *
 *   node test/csv2json_test.js
 *
 * SPDX-License-Identifier: CC-BY-NC-SA-4.0
 */
'use strict';

const fs = require('fs');
const path = require('path');
const { parseDefinitions, csvToJson, isHexSpelled } = require('../js/csv2json.js');

let fails = 0;
function eq(got, want, msg) {
    if (JSON.stringify(got) !== JSON.stringify(want)) {
        console.log(`  FAIL: ${msg}\n        got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`);
        fails++;
    }
}

const here = __dirname;
const schema = parseDefinitions(fs.readFileSync(path.join(here, 'records.example.h'), 'utf8'));
const recs = csvToJson(fs.readFileSync(path.join(here, 'records.example.csv'), 'utf8'), schema);

// The header is the schema: tags from the annotations, keys from the struct, columns positional.
eq(Object.keys(schema).sort(), ['FRX', 'LC', 'MSH'], 'every annotated record type is in the schema');
eq(schema.LC.map((f) => f.name), ['reason', 'bootcount'], 'and its keys are the struct fields, in declaration order');

const lc = recs.find((r) => r.tag === 'LC');
eq(lc.clock, '1000:7', 'the clock column is kept verbatim, whatever a platform stamps into it');
eq(lc.bootcount, 100, 'a numeric C type becomes a JSON number');

// THE ONE EXCEPTION, and the data declares it rather than the schema.
const frx = recs.filter((r) => r.tag === 'FRX');
eq(frx.length, 2, 'both FRX lines read');
eq(frx[0].station, '0xF1B', 'A COLUMN THE RECORD SPELLED IN HEX KEEPS ITS SPELLING: a station is an identifier, and 3867 is not how anything else in a system names that node');
eq(frx[1].station, '0x001', 'including the value that reads the same in either base -- the case a reader cannot tell apart, and so the one worth pinning');
eq(frx[0].sequence, 4660, 'while the field beside it, of the SAME C type, is still a number: the value says which is which, so no per-field annotation is needed');
eq(Number(frx[0].station), 3867, 'and a consumer that wants the number still has one, for free');

// AN ABSENT NUMBER IS `null`, AND A PRESENT ZERO IS STILL 0 (I.29). The fixture has carried the
// absent case since it was written -- `FRX,1003:91,0x001,4661,,22`, an unmeasured rssi -- and no
// assertion had ever looked at that column, which is exactly how `Number('') === 0` survived here
// for as long as it did. The two assertions below have to BOTH hold: a fix that turns absences into
// null and also turns real zeros into null has replaced one silent lie with another.
eq(frx[1].rssi, null, 'AN UNMEASURED RSSI IS null, NOT 0: the C decoders take the caller\'s own absent value, and 0 dBm is not merely a wrong reading, it is the strongest signal physically possible');
eq(frx[0].rssi, -83, 'while the reading beside it still decodes, sign and all');
eq(csvToJson('FRX,1:1,0x001,1,0,22\n', schema)[0].rssi, 0, 'AND A ZERO THAT IS REALLY THERE IS STILL 0 -- the twin of the case above, and the one a careless fix breaks');
eq(csvToJson('FRX,1:1,0x001,1,   ,22\n', schema)[0].rssi, null, 'all-whitespace counts as absent too, because Number(\' \') is 0 as well');
eq(JSON.parse(JSON.stringify(csvToJson('FRX,1:1,0x001,1,,22\n', schema)[0])).rssi, null, 'and it survives a JSON round trip as null rather than becoming 0 somewhere downstream');
eq(csvToJson('ZZZ,1:2,,8\n', schema)[0]._cols, ['', '8'], 'an unknown tag is untouched by this: its raw columns keep the empty string, because nothing claimed the column was a number');

// The predicate itself, at its edges: a bare hex word is NOT this (it would make every id a string).
eq([isHexSpelled('0xF1B'), isHexSpelled('0X1b'), isHexSpelled('0x0')], [true, true, true], 'a 0x-prefixed word is a spelled identifier');
eq([isHexSpelled('F1B'), isHexSpelled('3867'), isHexSpelled('0x'), isHexSpelled('0xZZ'), isHexSpelled('')], [false, false, false, false, false], 'a bare word, a decimal, and a malformed prefix are not');

// An unknown tag keeps its columns rather than being dropped: a reader of a store from a newer
// firmware has to be able to see that there was a record it could not name.
const unknown = csvToJson('ZZZ,1:2,9,8\n', schema);
eq(unknown[0]._cols, ['9', '8'], 'a record this schema does not know keeps its raw columns under _cols');

console.log(fails === 0 ? `  ok: ${recs.length} records, ${Object.keys(frx[0]).length} fields on an FRX` : '  FAILURES');
process.exit(fails === 0 ? 0 : 1);
