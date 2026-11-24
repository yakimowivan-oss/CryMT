# The colour of one or more pixels of a target after every draw of a CryMT RenderDoc capture (PickPixel; where the pixel
# history of rdc_pixel.py finds only the clears), the draws that changed it with their blend factors, depth test and
# textures. Runs inside RenderDoc's Python:
#   RDC_FILE=<capture.rdc> RDC_TARGET=<resource id number> RDC_PIXELS="946,703 860,715" RDC_OUT=<report.txt>
#   [RDC_FROM=<event> RDC_TO=<event>] qrenderdoc.exe --python tools\prof\rdc_pick.py
import os
import traceback

import renderdoc as rd

path = os.environ.get('RDC_FILE', '')
out_path = os.environ.get('RDC_OUT') or path + '.pick.txt'
pixels = [tuple(int(v) for v in p.split(',')) for p in os.environ.get('RDC_PIXELS', '0,0').split()]
lo, hi = int(os.environ.get('RDC_FROM', '0')), int(os.environ.get('RDC_TO', '1000000000'))
lines = []


def finish(code):
    with open(out_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')
    os._exit(code)


try:
    try:
        rd.InitialiseReplay(rd.GlobalEnvironment(), [])
    except Exception:
        pass
    cap = rd.OpenCaptureFile()
    cap.OpenFile(path, '', None)
    result, ctrl = cap.OpenCapture(rd.ReplayOptions(), None)
    F = rd.ActionFlags
    draws = []

    def walk(a):
        if (a.flags & (F.Drawcall | F.Dispatch | F.Copy | F.Resolve)) and lo <= a.eventId <= hi:
            draws.append(a)
        for c in a.children:
            walk(c)

    for r in ctrl.GetRootActions():
        walk(r)
    textures = {t.resourceId: t for t in ctrl.GetTextures()}
    target = next(t.resourceId for t in ctrl.GetTextures() if str(t.resourceId).endswith('::' + os.environ['RDC_TARGET']))
    sub = rd.Subresource(0, 0, 0)
    last = {}
    for a in draws:
        ctrl.SetFrameEvent(a.eventId, False)
        changed = []
        for p in pixels:
            v = ctrl.PickPixel(target, p[0], p[1], sub, rd.CompType.Typeless).floatValue
            v = tuple(round(x, 4) for x in v[:4])
            if last.get(p) != v:
                changed.append((p, last.get(p), v))
                last[p] = v
        if not changed:
            continue
        info = ''
        try:
            st = ctrl.GetPipelineState()
            b = st.GetColorBlends()[0]
            info = 'blend %d %s %s' % (b.enabled, str(b.colorBlend.source).split('.')[-1], str(b.colorBlend.destination).split('.')[-1])
            d12 = ctrl.GetD3D12PipelineState()
            info += ' depth %s%s' % (str(d12.outputMerger.depthStencilState.depthFunction).split('.')[-1], ' write' if d12.outputMerger.depthStencilState.depthWrites else '')
            names = []
            for u in st.GetReadOnlyResources(rd.ShaderStage.Pixel, True):
                t = textures.get(u.descriptor.resource)
                if t:
                    names.append('%dx%d' % (t.width, t.height))
            info += ' ps %s [%s]' % (str(st.GetShader(rd.ShaderStage.Pixel)).split('::')[-1], ' '.join(names))
        except Exception as e:
            info = str(e)
        for p, old, new in changed:
            add = tuple(round(n - o, 4) for n, o in zip(new, old)) if old else None
            lines.append('ev %6d px %s: %s (change %s) %s' % (a.eventId, p, new[:3], add[:3] if add else '-', info))
    finish(0)
except Exception:
    lines.append(traceback.format_exc())
    finish(1)
