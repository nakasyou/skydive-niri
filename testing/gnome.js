import Gio from 'gi://Gio';
import {parseScene} from '../gnome/scene.js';

const child = Gio.Subprocess.new([ARGV[0], 'scenes'], Gio.SubprocessFlags.STDOUT_PIPE);
const [, output] = child.communicate_utf8(null, null);
const scenes = output.trim().split('\n');
if (!child.get_successful() || scenes.length !== 6)
    throw new Error('Failed to generate test scenes');
for (const json of scenes) {
    if (JSON.stringify(parseScene(json)) !== JSON.stringify(JSON.parse(json)))
        throw new Error('GNOME rejected a desktop scene');
}

function reject(json) {
    if (parseScene(json) !== null)
        throw new Error('Accepted invalid scene ' + json);
}

const shape = { kind: "rect", points: [{ x: 1, y: 2 }, { x: 4, y: 5 }],
  width: 3, stroke: "#ffffff", fill: "#12345678" };
const scene = { width: 640, height: 360, canvases: [], shapes: [shape] };
reject("{");
for (const invalid of [
  null, { ...scene, width: 0 }, { ...scene, canvases: [null] }, { ...scene, shapes: {} },
  ...[null, { ...shape, canvas: "missing" }, { ...shape, stroke: "#zzzzzz" },
    { ...shape, points: [{ x: 0, y: 0 }] }, { ...shape, points: [null, null] },
    { ...shape, kind: "arc", radius: -1 }, { ...shape, kind: "label", text: {} },
  ].map(s => ({ ...scene, shapes: [s] })),
]) reject(JSON.stringify(invalid));
