const init = require('./raid_engine.js');
const fs = require('fs');
init({ print: (t) => process.stdout.write(t), printErr: (t) => process.stderr.write(t) }).then((m) => {
  const buf = fs.readFileSync('../../assets/songs/watermelon/watermelon.raid');
  m.FS.writeFile('/chart.raid', buf);
  const cmd = m.cwrap('raid_cmd', 'number', ['string','string','string','string']);
  for (const c of ['info','meta','stacksums']) {
    console.log('=== ' + c + ' ===');
    const t0 = Date.now();
    const rc = cmd(c, '/chart.raid', '', '');
    console.log(`[rc=${rc} ${Date.now()-t0}ms]`);
  }
});
