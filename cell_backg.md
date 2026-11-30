# Cell Background Rendering (Table Styles) — Implementation Notes

## Goal

Render table cell backgrounds and text colors defined by Word table styles
(e.g. `Grid Table 4 - Accent 1` header row with blue fill and white text).

## Current State

The viewer currently:

- Parses basic table structure (`w:tbl`, `w:tr`, `w:tc`) and direct cell shading
  (`w:tcPr/w:shd`).
- Does **not** resolve table styles (`w:tblStyle`) or conditional formatting
  (`w:tblStylePr` such as `firstRow`, `firstCol`, `band1Horz`).
- Therefore tables whose header styling comes only from a table style render with
  no background and default (black) text.

## Where to Implement

### 1. Data model (`litedocx/src/docx_model.h`)

Add a conditional cell style and extend `StyleDef`:

```cpp
struct TableCellStyle
{
    std::string shading; // fill RRGGBB or empty
    RunProps    run;     // color, bold, italic, ...
};

struct StyleDef
{
    // ... existing fields ...
    std::map<std::string, TableCellStyle> table_cond; // keyed by w:type
};
```

### 2. Style parsing (`litedocx/src/docx_style.cpp`)

In `parse_styles()`, for styles with `w:type="table"`, parse `w:tblStylePr`:

```cpp
if (st.type == "table")
{
    for (const XmlNode* tsp : sn->children_named("tblStylePr"))
    {
        std::string type = tsp->attr("w:type");
        if (type.empty()) continue;
        TableCellStyle cs;
        if (const XmlNode* tcPr = tsp->child("tcPr"))
        {
            if (const XmlNode* shd = tcPr->child("shd"))
                cs.shading = norm_color(shd->attr("w:fill"));
        }
        parse_run_props(tsp->child("rPr"), cs.run);
        st.table_cond[type] = cs;
    }
}
```

### 3. Table rendering (`litedocx/src/docx_builder.cpp` / `docx_builder.h`)

In `process_table()`:

- Read `w:tblStyle` from `tblPr`.
- Read `w:tblLook` bits (`firstRow`, `firstCol`, `lastRow`, `lastCol`,
  `noHBand`, `noVBand`).
- Look up the table style in `m_model.styles.styles`.
- For each cell, determine applicable conditional keys in priority order:
  `firstRow`, `lastRow`, `firstCol`, `lastCol`, then banding.
- Apply cumulatively:
  - shading only if the cell has no direct `w:shd`;
  - text color / bold only if the condition defines them.
- Propagate inherited text color/bold to runs inside the cell.

## Warning: Crash Risk

Previous attempts to implement this feature caused **crashes on paragraph edit**
(`ld_paragraph_replace_text` / `ld_paragraph_set_ooxml` rebuild path).

Observed failure mode:

- The builder is invoked again during document rebuild after an edit.
- Table style resolution and conditional formatting interacted badly with the
  rebuild path, leading to a null function pointer / segmentation fault.
- Even partially enabling the feature (shading only) reproduced the crash.

Root cause was **not fully identified**. Suspected areas:

- Lifetime/validity of `StyleDef*` / `table_cond` references during rebuild.
- State leakage between cells (`m_has_cell_*` flags not reset on all paths,
  including vmerge skip and empty cells).
- Cumulative application of multiple conditions mutating `RunProps` in place.

## Recommended Approach for a Safe Reimplementation

1. Start with **shading only**, no text color/bold inheritance.
2. Reset all inherited-state flags at the **start** of every cell, including
   skipped (vmerge) and empty cells.
3. Avoid storing raw pointers into `std::map` across rebuilds; look up by id
   each time and copy values.
4. Add defensive checks (`tbl_style` null, `table_cond` empty).
5. Test editing paragraphs in documents **with** and **without** tables before
   enabling text color/bold.
6. Keep the table-flattening fix (`ld_paragraph_set_ooxml` in-place replacement)
   intact; do not revert it.

## Files Involved

- `litedocx/src/docx_model.h`
- `litedocx/src/docx_style.cpp`
- `litedocx/src/docx_builder.h`
- `litedocx/src/docx_builder.cpp`
- `litedocx/src/litedocx_c.cpp` (must keep in-place edit fix)
