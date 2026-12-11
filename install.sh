#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST_DIR="${1:-$HOME/.local/share/doublecmd/plugins/wlx/step_stl_viewer}"
BUILD_DIR="$SCRIPT_DIR/build"

if [[ ! -f "$BUILD_DIR/step_stl_viewer.wlx" ]]; then
    echo "Building step_stl_viewer.wlx..."
    make -C "$SCRIPT_DIR" all
fi

echo "Installing plugin files to: $DEST_DIR"
mkdir -p "$DEST_DIR/occt"
cp -f "$BUILD_DIR/step_stl_viewer.wlx" "$DEST_DIR/step_stl_viewer.wlx"
cp -f "$BUILD_DIR/step_worker.js" "$DEST_DIR/step_worker.js"
chmod +x "$DEST_DIR/step_stl_viewer.wlx" "$DEST_DIR/step_worker.js"
cp -f "$BUILD_DIR/occt/occt-import-js.js" "$DEST_DIR/occt/"
cp -f "$BUILD_DIR/occt/occt-import-js.wasm" "$DEST_DIR/occt/"
cp -f "$BUILD_DIR/occt/"license.*.txt "$DEST_DIR/occt/"

DC_XML="${XDG_CONFIG_HOME:-$HOME/.config}/doublecmd/doublecmd.xml"
PLUGIN_PATH="$DEST_DIR/step_stl_viewer.wlx"
DETECT_STR='EXT="STEP" | EXT="STP" | EXT="P21" | EXT="STL"'

if [[ -f "$DC_XML" ]]; then
    if pgrep -x doublecmd >/dev/null 2>&1; then
        echo ""
        echo "NOTE: Double Commander is currently running."
        echo "Double Commander overwrites doublecmd.xml when it closes."
        echo "Either:"
        echo "  1) In Double Commander, open Configuration -> Options -> Plugins -> Plugins WLX,"
        echo "     click Add, and choose:"
        echo "       $PLUGIN_PATH"
        echo "  OR"
        echo "  2) Close Double Commander and re-run ./install.sh to auto-register in doublecmd.xml."
    else
        cp -f "$DC_XML" "${DC_XML}.bak"
        python3 - "$DC_XML" "$PLUGIN_PATH" "$DETECT_STR" <<'PY'
import sys
import xml.etree.ElementTree as ET

xml_path, plugin_path, detect_str = sys.argv[1], sys.argv[2], sys.argv[3]
tree = ET.parse(xml_path)
root = tree.getroot()
plugins = root.find("Plugins")
if plugins is None:
    plugins = ET.SubElement(root, "Plugins")
wlx_list = plugins.find("WlxPlugins")
if wlx_list is None:
    wlx_list = ET.SubElement(plugins, "WlxPlugins")

updated = False
for node in wlx_list.findall("WlxPlugin"):
    name_el = node.find("Name")
    path_el = node.find("Path")
    if (name_el is not None and name_el.text == "step_stl_viewer") or \
       (path_el is not None and path_el.text and "step_stl_viewer.wlx" in path_el.text):
        node.set("Enabled", "True")
        if name_el is not None:
            name_el.text = "step_stl_viewer"
        if path_el is not None:
            path_el.text = plugin_path
        det_el = node.find("DetectString")
        if det_el is None:
            det_el = ET.SubElement(node, "DetectString")
        det_el.text = detect_str
        updated = True
        break

if not updated:
    item = ET.SubElement(wlx_list, "WlxPlugin", {"Enabled": "True"})
    ET.SubElement(item, "Name").text = "step_stl_viewer"
    ET.SubElement(item, "Path").text = plugin_path
    ET.SubElement(item, "DetectString").text = detect_str

ET.indent(tree, space="  ")
tree.write(xml_path, encoding="utf-8", xml_declaration=True)
print("Registered step_stl_viewer in", xml_path)
PY
    fi
fi

echo "Done! Installed: $PLUGIN_PATH"
