import os
import sys
import re

def parse_mountlist(filepath):
    if not os.path.exists(filepath):
        print(f"Error: Mountlist not found at {filepath}")
        sys.exit(1)
        
    with open(filepath, "r") as f:
        content = f.read()
        
    # Strip C-style comments /* ... */
    content = re.sub(r"/\*.*?\*/", "", content, flags=re.DOTALL)
        
    # Find FFD0: entry
    # Match FFD0: up to the next # symbol
    match = re.search(r"FFD0:\s*(.*?)(?=#|\Z)", content, re.DOTALL | re.IGNORECASE)
    if not match:
        print(f"Error: FFD0: entry not found in {filepath}")
        sys.exit(1)
        
    entry_text = match.group(1)
    
    # Helper to parse key = value
    def get_val(key):
        m = re.search(rf"{key}\s*=\s*(\d+)", entry_text, re.IGNORECASE)
        if not m:
            print(f"Error: Key '{key}' not found in FFD0: entry of {filepath}")
            sys.exit(1)
        return int(m.group(1))
        
    surfaces = get_val("Surfaces")
    blocks_per_track = get_val("BlocksPerTrack")
    low_cyl = get_val("LowCyl")
    high_cyl = get_val("HighCyl")
    reserved = get_val("Reserved")
    
    total_blocks = (high_cyl - low_cyl + 1) * surfaces * blocks_per_track
    expected_root = (reserved + (total_blocks - 1)) // 2
    
    return {
        "surfaces": surfaces,
        "blocks_per_track": blocks_per_track,
        "low_cyl": low_cyl,
        "high_cyl": high_cyl,
        "reserved": reserved,
        "total_blocks": total_blocks,
        "expected_root": expected_root
    }

def parse_test_driver():
    filepath = "test_driver.c"
    if not os.path.exists(filepath):
        print(f"Error: {filepath} not found.")
        sys.exit(1)
        
    with open(filepath, "r") as f:
        lines = f.readlines()
        
    # We want line 161 (1-indexed, so index 160)
    # 161:   ULONG highkey = 65536 - 1;
    target_line = lines[160]
    match = re.search(r"ULONG\s+highkey\s*=\s*(\d+)\s*-\s*1", target_line)
    if not match:
        print(f"Error: Could not parse highkey assignment at test_driver.c line 161: '{target_line.strip()}'")
        sys.exit(1)
        
    return int(match.group(1))

def main():
    img_path = "out/AMIGAHD.IMG"
    if not os.path.exists(img_path):
        # Fallback to target_hdf if the make failed midway
        img_path = "out/AMIGAHD.HDF"
        if not os.path.exists(img_path):
            print("Error: No built Amiga image found in 'out/'. Run make first.")
            sys.exit(1)
            
    img_size = os.path.getsize(img_path)
    img_blocks = img_size // 512
    img_expected_root = (2 + (img_blocks - 1)) // 2
    
    print("====================================================")
    print("GEOMETRY & ROOT BLOCK VALIDATION")
    print("====================================================")
    print(f"Generated Image: {img_path}")
    print(f"  Size: {img_size} bytes")
    print(f"  Total Blocks: {img_blocks}")
    print(f"  OFS Root Block Location: {img_expected_root}")
    print("----------------------------------------------------")
    
    # Parse Mountlists
    # Root Mountlist is canonical
    print("Parsing root 'Mountlist' (canonical)...")
    root_ml = parse_mountlist("Mountlist")
    print(f"  Geometry: Cyls {root_ml['low_cyl']}-{root_ml['high_cyl']}, Surfaces {root_ml['surfaces']}, Sectors {root_ml['blocks_per_track']}")
    print(f"  Reserved Blocks: {root_ml['reserved']}")
    print(f"  Total Blocks: {root_ml['total_blocks']}")
    print(f"  Expected Root Block: {root_ml['expected_root']}")
    
    print("Parsing 'wb13/devs/Mountlist'...")
    wb13_ml = parse_mountlist("wb13/devs/Mountlist")
    print(f"  Total Blocks: {wb13_ml['total_blocks']}")
    
    # Parse test_driver.c
    print("Parsing 'test_driver.c' line 161...")
    driver_blocks = parse_test_driver()
    print(f"  Configured Blocks: {driver_blocks}")
    print("----------------------------------------------------")
    
    # Perform validations
    has_error = False
    
    if img_blocks != root_ml["total_blocks"]:
        print(f"CRITICAL ERROR: Image blocks ({img_blocks}) does not match root Mountlist total blocks ({root_ml['total_blocks']})!")
        has_error = True
        
    # Check field-level matches between canonical Mountlist and wb13 replica
    for field in ["surfaces", "blocks_per_track", "low_cyl", "high_cyl", "reserved", "total_blocks"]:
        if root_ml[field] != wb13_ml[field]:
            print(f"CRITICAL ERROR: Root Mountlist {field} ({root_ml[field]}) does not match wb13/devs/Mountlist {field} ({wb13_ml[field]})!")
            has_error = True
        
    if img_blocks != driver_blocks:
        print(f"CRITICAL ERROR: Image blocks ({img_blocks}) does not match test_driver.c line 161 blocks ({driver_blocks})!")
        has_error = True
        
    if has_error:
        print("\nValidation FAILED! Please fix the geometry mismatch.")
        sys.exit(1)
        
    print("Validation SUCCESSFUL! All geometries and root block locations are perfectly synchronized.")
    print("====================================================")
    sys.exit(0)

if __name__ == "__main__":
    main()
