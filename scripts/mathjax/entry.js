// TeX in, SVG out, with no DOM: QJSEngine calls hypeMath.hypeTexToSvg(tex). QJSEngine has no
// globalThis, so the bundle's --global-name makes hypeMath a top-level var.
import {mathjax} from 'mathjax-full/js/mathjax.js';
import {TeX} from 'mathjax-full/js/input/tex.js';
import {SVG} from 'mathjax-full/js/output/svg.js';
import {liteAdaptor} from 'mathjax-full/js/adaptors/liteAdaptor.js';
import {RegisterHTMLHandler} from 'mathjax-full/js/handlers/html.js';
import 'mathjax-full/js/input/tex/base/BaseConfiguration.js';
import 'mathjax-full/js/input/tex/ams/AmsConfiguration.js';
import 'mathjax-full/js/input/tex/newcommand/NewcommandConfiguration.js';
import 'mathjax-full/js/input/tex/boldsymbol/BoldsymbolConfiguration.js';
import 'mathjax-full/js/input/tex/braket/BraketConfiguration.js';
import 'mathjax-full/js/input/tex/cancel/CancelConfiguration.js';
import 'mathjax-full/js/input/tex/color/ColorConfiguration.js';
import 'mathjax-full/js/input/tex/mathtools/MathtoolsConfiguration.js';

const adaptor = liteAdaptor();
RegisterHTMLHandler(adaptor);
const tex = new TeX({
  packages: ['base', 'ams', 'newcommand', 'boldsymbol', 'braket', 'cancel', 'color', 'mathtools'],
  // Throw instead of drawing the error in red, so `hype check` can name it.
  formatError(jax, error) { throw error; },
});
const document = mathjax.document('', {InputJax: tex, OutputJax: new SVG({fontCache: 'none'})});

// Returns {svg} or {error}: MathJax's TexError isn't an Error, so C++ couldn't tell a throw apart.
export function hypeTexToSvg(source) {
  try {
    return {svg: toSvg(source)};
  } catch (error) {
    return {error: String(error && error.message || error)};
  }
}

function toSvg(source) {
  let svg = adaptor.innerHTML(document.convert(source, {display: true}));
  // The size comes from the viewBox; ex units and inline styles mean nothing to Qt.
  svg = svg.replace(/^<svg([^>]*)>/, (m, attributes) =>
    '<svg' + attributes.replace(/\s(width|height|style)="[^"]*"/g, '') + '>');
  // Qt can't draw nested <svg> elements, which MathJax uses for stretched delimiters such as
  // \big\lVert. Each becomes a group that maps its viewBox onto its box.
  let nested = 0;
  svg = svg.replace(/<svg\b([^>]*)>/g, (m, attributes) => {
    if (nested++ === 0) return m;
    const get = name => {
      const found = attributes.match(new RegExp('\\s' + name + '="([^"]*)"'));
      return found ? found[1] : null;
    };
    const [vx, vy, vw, vh] = (get('viewBox') || '0 0 1 1').split(/\s+/).map(Number);
    const w = Number(get('width') || vw), h = Number(get('height') || vh);
    const x = Number(get('x') || 0), y = Number(get('y') || 0);
    return `<g transform="translate(${x} ${y}) scale(${w / vw} ${h / vh}) translate(${-vx} ${-vy})">`;
  });
  const last = svg.lastIndexOf('</svg>');
  return svg.slice(0, last).replace(/<\/svg>/g, '</g>') + svg.slice(last);
}
