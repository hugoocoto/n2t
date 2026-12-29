// rfc.typ - typeset documents that look like plain-text IETF RFCs.
//
// Everything sits on a fixed character grid: a monospace font, 72 columns,
// a fixed number of lines per page, body text indented 3 columns, section
// headings flush left, "o" bullets, dot-leader TOC, ASCII tables, and the
// classic "RFC NNNN    Title    Date" / "Authors    Category    [Page N]"
// running header and footer.
//
//   #import "rfc.typ": *
//   #show: rfc.with(number: "9999", title: [...], ...)

#let _cfg = state("rfc-config", none)

// ---------------------------------------------------------------------------
// String helpers. The grid-exact parts (front block, TOC, tables, captions,
// header/footer) are built as plain strings and padded with spaces.

#let _len(s) = s.clusters().len()
#let _spaces(n) = " " * calc.max(n, 0)

#let _center-pos(s, width, up) = {
  let gap = (width - _len(s)) / 2
  if up { calc.ceil(gap) } else { calc.floor(gap) }
}

// Left, centered and right-aligned text on a single line of `width` columns.
#let _lcr(l, c, r, width, up: false) = {
  let line = l
  if c != "" {
    line += _spaces(calc.max(_center-pos(c, width, up) - _len(l), 1)) + c
  }
  if r != "" {
    line += _spaces(calc.max(width - _len(line) - _len(r), 1)) + r
  }
  line
}

// One line of verbatim text. Leading spaces become fixed horizontal space so
// they survive at the start of a line; inner runs of spaces are kept as-is.
// Characters past `max` columns are shown in red: RFC lines can't be longer.
#let _line(s, cw, max: none) = {
  let t = s.trim(at: start)
  let n = _len(s) - _len(t)
  if n > 0 { h(n * cw) }
  if max != none and _len(s) > max {
    let cl = t.clusters()
    let k = calc.max(max - n, 0)
    text(cl.slice(0, k).join(default: ""))
    text(fill: red, cl.slice(k).join(default: ""))
  } else { text(t) }
}

// A block of verbatim lines, positioned relative to column 0 of the page.
#let _grid-lines(lines, dx: 0) = context {
  let c = _cfg.get()
  pad(left: (dx - c.indent) * c.cw,
    lines.map(l => _line(l, c.cw, max: c.columns - dx)).join(linebreak()))
}

// ---------------------------------------------------------------------------
// Numbering

#let _appendix-numbering(..n) = {
  let n = n.pos()
  numbering("A", n.first()) + n.slice(1).map(x => "." + str(x)).join(default: "") + "."
}

#let _is-appendix(h) = h.supplement == [Appendix]

// The label printed in front of a heading: "2.1.", "Appendix A.", "A.1.".
#let _heading-label(h) = {
  if h.numbering == none { return "" }
  let num = numbering(h.numbering, ..counter(heading).at(h.location()))
  if _is-appendix(h) and h.level == 1 { "Appendix " + num } else { num }
}

// What `@target` prints: "Section 2.1", "Appendix B", "Figure 1", "[RFC2119]".
// Returns the element and its text, or none for targets it doesn't handle.
#let _ref-target(target) = {
  let el = query(target).at(0, default: none)
  if el == none { return none }
  let t = if el.func() == heading and el.numbering != none {
    let kind = if _is-appendix(el) { "Appendix" } else { "Section" }
    kind + " " + numbering(el.numbering, ..counter(heading).at(el.location())).trim(".", at: end)
  } else if el.func() == heading {
    "Section \"" + el.body + "\""
  } else if el.func() == figure and el.kind == "rfc-reference" {
    "[" + str(target) + "]"
  } else if el.func() == figure {
    el.supplement + " " + numbering(el.numbering, ..el.counter.at(el.location()))
  } else { return none }
  (el, t)
}

// Flattens content to a plain string. Needs context to resolve references.
#let _str(c) = {
  if c == none or c == auto { "" }
  else if type(c) == str { c }
  else if type(c) in (int, float) { str(c) }
  else if type(c) != content { "" }
  else if c.func() == ref {
    let r = _ref-target(c.target)
    if r == none { "" } else { _str(r.last()) }
  }
  else if c.has("text") { if type(c.text) == str { c.text } else { _str(c.text) } }
  else if c.has("children") { c.children.map(_str).join(default: "") }
  else if c.has("body") { _str(c.body) }
  else if c.func() == [ ].func() { " " }
  else if c.func() == linebreak { "\n" }
  else if c.func() == smartquote { if c.double { "\"" } else { "'" } }
  else { "" }
}

// The text of a verbatim body: a string, a raw block, or content holding
// one, e.g. `[ ```...``` ]` with whitespace around the backticks.
#let _verbatim(c) = {
  if type(c) == str { return c }
  if c.func() == raw { return c.text }
  let raws = if c.has("children") { c.children.filter(x => x.func() == raw) } else { () }
  if raws.len() == 1 { raws.first().text } else { _str(c) }
}

// ---------------------------------------------------------------------------
// Public helpers

/// Unnumbered section heading, e.g. "Acknowledgements" or "Authors' Addresses".
#let unnumbered(body, level: 1, outlined: true) = heading(
  numbering: none, level: level, outlined: outlined, body,
)

/// Switches headings to appendix numbering: "Appendix A.", "A.1.", ...
/// Use as `#show: appendix`.
#let appendix(body) = {
  counter(heading).update(0)
  set heading(numbering: _appendix-numbering, supplement: [Appendix])
  body
}

/// Table of contents with dot leaders, on its own page. Lists every heading
/// that comes after it.
#let toc(title: "Table of Contents") = {
  pagebreak(weak: true)
  unnumbered(title, outlined: false)
  context {
    let c = _cfg.get()
    let entries = query(heading.where(outlined: true).after(here()))
    for h in entries {
      let label = _heading-label(h)
      let ind = c.indent + 2 * (h.level - 1)
      let first = _spaces(ind) + if label != "" { label + "  " } else { "" }
      let cont = _len(first)
      let page = str(counter(page).at(h.location()).first())

      // Wrap the title so it leaves room for the page number.
      let limit = c.columns - 4
      let lines = ()
      let cur = first
      let fresh = true
      for w in _str(h.body).split(" ").filter(w => w != "") {
        if fresh {
          cur += w
          fresh = false
        } else if _len(cur) + 1 + _len(w) <= limit {
          cur += " " + w
        } else {
          lines.push(cur)
          cur = _spaces(cont) + w
        }
      }

      // Dots on even columns (1-based), starting two columns past the text,
      // ending at column `columns - 4`; the page number is right-aligned.
      let e = _len(cur)
      let d = e + 2
      if calc.rem(d, 2) == 1 { d += 1 }
      if d <= c.columns - 4 {
        cur += _spaces(d - 1 - e)
        while _len(cur) + 1 <= c.columns - 4 { cur += ". " }
        cur = cur.trim(at: end)
      }
      cur += _spaces(c.columns - _len(cur) - _len(page)) + page
      lines.push(cur)

      // Only the section number and the page number take the link color;
      // the title and the dots use the text color.
      let rows = lines.enumerate().map(((i, s)) => {
        let cl = s.clusters()
        let cuts = ()
        if i == 0 and label != "" { cuts.push((ind, ind + _len(label))) }
        if i == lines.len() - 1 { cuts.push((cl.len() - _len(page), cl.len())) }
        let segs = ()
        let pos = 0
        for (a, b) in cuts {
          segs.push((cl.slice(pos, a).join(default: ""), false))
          segs.push((cl.slice(a, b).join(default: ""), true))
          pos = b
        }
        segs.push((cl.slice(pos).join(default: ""), false))
        // Leading spaces all sit in the first segment (labels and titles
        // never start with a space).
        let lead = _len(s) - _len(s.trim(at: start))
        segs.first().first() = segs.first().first().clusters().slice(lead).join(default: "")
        std.h(lead * c.cw)
        for (t, hl) in segs { text(fill: if hl { c.link } else { c.fg }, t) }
      })
      block(above: c.leading, below: c.leading, link(h.location(),
        pad(left: -c.indent * c.cw, rows.join(linebreak()))))
    }
  }
  pagebreak(weak: true)
}

/// Verbatim figure (ASCII art, code, test vectors). `body` is a raw block or
/// a string. `indent` counts columns from the body text (3 by default, so the
/// art starts at column 7 like in RFCs). A caption turns it into a numbered
/// "Figure N: ..." that `@label` can reference.
#let artwork(body, indent: 3, caption: none, breakable: auto) = {
  let lines = _verbatim(body).replace("\t", "        ").split("\n")
  while lines.len() > 0 and lines.last().trim() == "" { let _ = lines.pop() }
  let br = if breakable == auto { lines.len() > 40 } else { breakable }
  let art = block(breakable: br, context {
    let c = _cfg.get()
    let max = c.columns - c.indent - indent
    pad(left: indent * c.cw,
      lines.map(l => _line(l, c.cw, max: max)).join(linebreak()))
  })
  if caption == none { art }
  else { figure(art, kind: "rfc-figure", supplement: [Figure], caption: caption) }
}

/// ASCII table:
///
///   +------+-------+
///   | Chip | Speed |
///   +------+-------+
///   | ...  |  ...  |
///   +------+-------+
///
/// `header` and each row are arrays of cells (strings or content).
/// `align` is an array of `left`/`center`/`right`, one per column.
#let ascii-table(header: none, align: auto, caption: none, ..rows) = {
  let rows = rows.pos()
  let tbl = context {
    let rows = rows.map(r => r.map(_str))
    let header = if header == none { none } else { header.map(_str) }
    let all = if header == none { rows } else { (header,) + rows }
    let n = all.first().len()
    let aligns = if align == auto { (left,) * n } else { align }
    let widths = range(n).map(i => calc.max(..all.map(r => _len(r.at(i)))))

    let sep = "+" + widths.map(w => "-" * (w + 2)).join("+") + "+"
    let fmt(row) = "|" + range(n).map(i => {
      let s = row.at(i)
      let gap = widths.at(i) - _len(s)
      let a = aligns.at(i)
      let l = if a == right { gap } else if a == center { calc.ceil(gap / 2) } else { 0 }
      " " + _spaces(l) + s + _spaces(gap - l) + " "
    }).join("|") + "|"

    let lines = (sep,)
    if header != none { lines += (fmt(header), sep) }
    lines += rows.map(fmt) + (sep,)

    let c = _cfg.get()
    let avail = c.columns - c.indent
    let off = calc.max(_center-pos(sep, avail, false), 0)
    block(breakable: false, _grid-lines(lines.map(l => _spaces(c.indent + off) + l)))
  }
  if caption == none { block(tbl) }
  else { figure(tbl, kind: "rfc-table", supplement: [Table], caption: caption) }
}

/// A URI in angle brackets, as RFCs write them: <https://example.com>.
#let uri(u) = link(u, "<" + u + ">")

/// Entry in a References section. Cite it in the text with `@key`, which
/// prints "[key]".
///
///   #reference("RFC2119")[Bradner, S., "Key words ...", BCP 14, RFC 2119.]
#let reference(key, body) = [#figure(
    kind: "rfc-reference", supplement: none, numbering: none, outlined: false,
    context {
      let c = _cfg.get()
      let tag = "[" + key + "]"
      let hang = 11
      if _len(tag) + 2 <= hang {
        grid(columns: (hang * c.cw, 1fr), tag, body)
      } else {
        block(below: c.leading, tag)
        block(above: c.leading, pad(left: hang * c.cw, body))
      }
    },
  )#label(key)]

/// Entry in the Authors' Addresses section.
#let author(name, org: none, address: (), email: none, phone: none, uri: none) = context {
  let c = _cfg.get()
  let lines = (name,)
  if org != none { lines.push(org) }
  lines += address
  let contact = ()
  if phone != none { contact.push("Phone: " + phone) }
  if email != none { contact.push("Email: " + email) }
  if uri != none { contact.push("URI:   " + uri) }
  // Authors are separated by two blank lines.
  block(above: c.blank, below: 3 * c.line - c.size, breakable: false, {
    _grid-lines(lines.map(l => _spaces(c.indent) + l))
    if contact.len() > 0 {
      block(above: c.blank, _grid-lines(contact.map(l => _spaces(c.indent) + l)))
    }
  })
}

// ---------------------------------------------------------------------------
// Boilerplate (RFC 7841, BCP 78). Built from the options passed to `rfc`.

#let _stream-kind(s) = {
  if s.contains("IETF") or s.contains("Engineering Task Force") { "ietf" }
  else if s.contains("IAB") or s.contains("Architecture Board") { "iab" }
  else if s.contains("IRTF") or s.contains("Research Task Force") { "irtf" }
  else if s.contains("Independent") { "independent" }
  else { panic("unknown stream: " + s) }
}

#let _paras(..ps) = ps.pos().filter(p => p != none).join(parbreak())

#let _status-draft(m) = {
  let url = "https://datatracker.ietf.org/drafts/current/"
  _paras(
    [This Internet-Draft is submitted in full conformance with the
      provisions of BCP 78 and BCP 79.],
    [Internet-Drafts are working documents of the Internet Engineering
      Task Force (IETF). Note that other groups may also distribute
      working documents as Internet-Drafts. The list of current
      Internet-Drafts is at #link(url, url).],
    [Internet-Drafts are draft documents valid for a maximum of six
      months and may be updated, replaced, or obsoleted by other
      documents at any time. It is inappropriate to use Internet-Drafts
      as reference material or to cite them other than as "work in
      progress."],
    [This Internet-Draft will expire on #m.expires.],
  )
}

#let _status-rfc(m, consensus, research-group) = {
  let cat = m.category
  let standard = cat in ("Standards Track", "Best Current Practice")
  let p1 = (
    "Standards Track": "This is an Internet Standards Track document.",
    "Best Current Practice": "This memo documents an Internet Best Current Practice.",
    "Informational": "it is published for informational purposes.",
    "Experimental": "it is published for examination, experimental implementation, and evaluation.",
    "Historic": "it is published for the historical record.",
  ).at(cat, default: none)
  assert(p1 != none, message: "status-memo: unknown category: " + cat)
  if not standard {
    p1 = "This document is not an Internet Standards Track specification; " + p1
  }

  let p2 = ()
  if cat == "Experimental" {
    p2.push("This document defines an Experimental Protocol for the Internet community.")
  } else if cat == "Historic" {
    p2.push("This document defines a Historic Document for the Internet community.")
  }
  let not-candidate(by) = ("Documents approved for publication by the " + by
    + " are not candidates for any level of Internet Standard; see Section 2 of RFC 7841.")
  let kind = _stream-kind(m.stream)
  if kind == "ietf" {
    p2.push("This document is a product of the Internet Engineering Task Force (IETF).")
    p2.push(if consensus {
      "It represents the consensus of the IETF community. It has received public review and has been approved for publication by the Internet Engineering Steering Group (IESG)."
    } else {
      "It has been approved for publication by the Internet Engineering Steering Group (IESG)."
    })
    p2.push(if cat == "Standards Track" {
      "Further information on Internet Standards is available in Section 2 of RFC 7841."
    } else if cat == "Best Current Practice" {
      "Further information on BCPs is available in Section 2 of RFC 7841."
    } else {
      "Not all documents approved by the IESG are candidates for any level of Internet Standard; see Section 2 of RFC 7841."
    })
  } else if kind == "iab" {
    p2.push("This document is a product of the Internet Architecture Board (IAB) and represents information that the IAB has deemed valuable to provide for permanent record.")
    if consensus { p2.push("It represents the consensus of the Internet Architecture Board (IAB).") }
    p2.push(not-candidate("IAB"))
  } else if kind == "irtf" {
    p2.push("This document is a product of the Internet Research Task Force (IRTF). The IRTF publishes the results of Internet-related research and development activities. These results might not be suitable for deployment.")
    if research-group != none {
      let rg = research-group + " Research Group of the Internet Research Task Force (IRTF)."
      p2.push(if consensus { "This RFC represents the consensus of the " + rg }
        else { "This RFC represents the individual opinion(s) of one or more members of the " + rg })
    }
    p2.push(not-candidate("IRSG"))
  } else {
    p2.push("This is a contribution to the RFC Series, independently of any other RFC stream. The RFC Editor has chosen to publish this document at its discretion and makes no statement about its value for implementation or deployment.")
    p2.push(not-candidate("RFC Editor"))
  }

  let url = "https://www.rfc-editor.org/info/rfc" + m.number
  _paras(p1, p2.join(" "),
    [Information about the current status of this document, any errata,
      and how to provide feedback on it may be obtained at #link(url, url).])
}

/// "Status of This Memo" section. For an RFC its text depends on `stream`
/// and `category`; for an Internet-Draft it is the standard I-D notice.
/// - consensus: whether the document has IETF, IAB or research group
///   consensus (changes one sentence).
/// - research-group: IRTF stream only, e.g. "Crypto Forum".
#let status-memo(consensus: true, research-group: none) = {
  unnumbered(outlined: false)[Status of This Memo]
  context {
    let m = _cfg.get().meta
    if m.draft != none { _status-draft(m) }
    else { _status-rfc(m, consensus, research-group) }
  }
}

/// "Copyright Notice" section (IETF Trust Legal Provisions). IETF-stream
/// documents and drafts also get the Code Components sentence.
/// - license: "Revised BSD" or "Simplified BSD"; auto picks Revised from
///   2022 on (the IETF Trust switched in late 2021).
#let copyright-notice(license: auto) = {
  unnumbered(outlined: false)[Copyright Notice]
  context {
    let m = _cfg.get().meta
    let lic = if license != auto { license }
      else if m.year >= 2022 { "Revised BSD" } else { "Simplified BSD" }
    let code = m.draft != none or _stream-kind(m.stream) == "ietf"
    let url = "https://trustee.ietf.org/license-info"
    _paras(
      [Copyright (c) #m.year IETF Trust and the persons identified as the
        document authors. All rights reserved.],
      [This document is subject to BCP 78 and the IETF Trust's Legal
        Provisions Relating to IETF Documents (#link(url, url)) in effect on
        the date of publication of this document. Please review these
        documents carefully, as they describe your rights and restrictions
        with respect to this document.#if code [ Code Components extracted
        from this document must include #lic License text as described in
        Section 4.e of the Trust Legal Provisions and are provided without
        warranty as described in the #lic License.]],
    )
  }
}

// ---------------------------------------------------------------------------
// The template

/// - number: RFC number (string). Used for the header ("RFC 8439") and the
///   front block unless you pass `front-left` yourself.
/// - title: document title, centered on page 1. Use `\` to break lines.
/// - short-title: title for the running header (defaults to `title`).
/// - authors: footer text, e.g. "Nir & Langley".
/// - date: a string ("June 2018") or a datetime. Drafts need a datetime
///   (or `expires`): it is printed as "19 October 2026" on page 1.
/// - category: e.g. "Informational", "Standards Track". For a draft, its
///   intended status.
/// - draft: draft name, e.g. "draft-nir-cfrg-chacha20-poly1305-06". Turns
///   the document into an Internet-Draft: "Internet-Draft" header, I-D
///   page-1 block, "Expires <date>" footer, draft name under the title.
/// - workgroup: drafts only, top left of page 1.
/// - expires: drafts only; auto is 185 days after `date`, like xml2rfc.
/// - subtitle: line(s) under the title; auto is the draft name for a
///   draft and nothing for an RFC.
/// - front-left / front-right: the two columns of the page-1 block. auto
///   builds them from the options here; an array (of strings or content)
///   replaces a column; a function gets the default lines and returns new
///   ones, e.g. `l => l.map(s => s.replace("Category:", "Status:"))`.
///   front-right defaults to `authors-front` + `front-date`.
/// - front-date: the date under the authors on page 1 (none to hide it);
///   auto is `date` ("19 October 2026" for a draft).
/// - authors-front: array of (name, org) pairs shown top right on page 1.
/// - stream, obsoletes, updates, issn: optional page-1 metadata.
/// - header-left / header-center / header-right, footer-left /
///   footer-center / footer-right: the six running header and footer
///   slots. Each takes auto (the default shown below), none (empty), a
///   string or content, or a function of the page number, e.g.
///   `p => "Page " + str(p)`. Defaults:
///     header: "RFC <number>" or "Internet-Draft" | short-title | date
///     footer: authors | category or "Expires <date>" | "[Page N]"
///   The header is not shown on page 1.
/// - theme: "light", "dark" (rfc-editor.org's colors), or a dictionary
///   `(bg: color, fg: color, link: color)`; `link` defaults to `fg` and
///   `bg: none` leaves the page unfilled (best for printing).
#let rfc(
  number: "XXXX",
  title: [Untitled],
  subtitle: auto,
  short-title: none,
  authors: "",
  authors-front: (),
  date: "",
  category: "Informational",
  stream: "Internet Engineering Task Force (IETF)",
  obsoletes: none,
  updates: none,
  issn: "2070-1721",
  draft: none,
  workgroup: "Network Working Group",
  expires: auto,
  front-left: auto,
  front-right: auto,
  front-date: auto,
  header-left: auto,
  header-center: auto,
  header-right: auto,
  footer-left: auto,
  footer-center: auto,
  footer-right: auto,
  font: ("Liberation Mono", "DejaVu Sans Mono"),
  font-size: 10pt,
  theme: "light",
  line-height: 1.2,
  paper: "us-letter",
  columns: 72,
  lines-per-page: 56,
  indent: 3,
  bullets: ("o", "*", "+", "-"),
  sentence-spacing: true,
  body,
) = context {
  // Colors from www.rfc-editor.org (its light and dark modes).
  let th = if type(theme) == str {
    (
      light: (bg: none, fg: black, link: rgb("#1c62b6")),
      dark: (bg: rgb("#00070f"), fg: white, link: rgb("#3cc0fd")),
    ).at(theme)
  } else { theme }
  let link-fill = th.at("link", default: th.fg)
  // Set before the page so the running header and footer pick it up too.
  set text(font: font, size: font-size, fill: th.fg)
  let cw = measure(text(font: font, size: font-size, "0")).width
  let size = font-size
  let line = size * line-height
  let leading = line - size
  let blank = line + leading

  let (pw, ph) = (
    "us-letter": (8.5in, 11in),
    "a4": (210mm, 297mm),
  ).at(paper)

  // Horizontal: the 72-column grid is centered; the text area starts at
  // column `indent`. A hair of slack keeps full-width lines from wrapping.
  let x0 = (pw - columns * cw) / 2
  let eps = cw / 100
  // Vertical: header on line 1, body from line 4 to line N-3, footer on N.
  let y0 = (ph - lines-per-page * line) / 2

  let fmt-date(f) = if type(date) == datetime { date.display(f) } else { date }
  let month-year = fmt-date("[month repr:long] [year]")
  let full-date = fmt-date("[day padding:none] [month repr:long] [year]")
  let expires = if draft == none { none } else if expires != auto { expires }
    else if type(date) == datetime {
      (date + duration(days: 185)).display("[day padding:none] [month repr:long] [year]")
    } else { panic("a draft needs `date` as a datetime, or `expires`") }
  let year = if type(date) == datetime { date.year() } else {
    let m = str(date).matches(regex("\d{4}"))
    if m.len() > 0 { int(m.last().text) } else { datetime.today().year() }
  }

  // A header/footer slot as a one-line string for page `p`.
  let slot(v, default, p) = {
    let v = if v == auto { default } else { v }
    let v = if type(v) == function { v(p) } else { v }
    _str(v).split("\n").map(str.trim).join(" ")
  }
  let hdr = (
    left: if draft != none { "Internet-Draft" } else { "RFC " + number },
    center: if short-title == none { title } else { short-title },
    right: month-year,
  )
  let ftr = (
    left: authors,
    center: if draft != none { "Expires " + expires } else { category },
    right: p => "[Page " + str(p) + "]",
  )

  set page(
    fill: th.bg,
    width: pw,
    height: ph,
    margin: (
      left: x0 + indent * cw,
      right: x0 - eps,
      top: y0 + 3 * line,
      bottom: ph - y0 - 3 * line - (lines-per-page - 6) * line,
    ),
    header-ascent: 3 * line - size,
    footer-descent: 2 * line,
    header: context {
      let p = counter(page).get().first()
      if p > 1 {
        _grid-lines((_lcr(slot(header-left, hdr.left, p),
          slot(header-center, hdr.center, p),
          slot(header-right, hdr.right, p), columns, up: true),))
      }
    },
    footer: context {
      let p = counter(page).get().first()
      _grid-lines((_lcr(slot(footer-left, ftr.left, p),
        slot(footer-center, ftr.center, p),
        slot(footer-right, ftr.right, p), columns),))
    },
  )

  _cfg.update((cw: cw, size: size, line: line, leading: leading, blank: blank,
    indent: indent, columns: columns, fg: th.fg, link: link-fill,
    meta: (number: number, stream: stream, category: category, draft: draft,
      expires: expires, year: year)))

  // Every line box is exactly 1em tall; the leading tops it up to one grid
  // line, and a blank line is one more grid line.
  set text(top-edge: 0.8em, bottom-edge: -0.2em, hyphenate: false,
    ligatures: false, lang: "en")
  set par(justify: false, linebreaks: "simple", leading: leading,
    spacing: blank, first-line-indent: 0pt)
  set block(spacing: blank)
  set smartquote(enabled: false)

  // Undo Typst's typographic substitutions: an RFC is ASCII.
  show "–": "--"
  show "—": "---"
  show "…": "..."

  // Two spaces between sentences. A lowercase letter, digit or closing
  // bracket before the period keeps initials like "D. J." single-spaced.
  // "^" catches a period right after a citation or reference: "[RFC1]. It".
  show regex("(^|[a-z0-9)\]\"'])[.?!][\"')]? [A-Z(\[\"]"): it => {
    if sentence-spacing { it.text.replace(" ", "  ") } else { it }
  }

  // xml2rfc only breaks hyphenated words between lowercase letters
  // ("little-endian"), never things like "SUF-CMA" or "AES-128-GCM".
  show regex("[\w-]*([A-Z0-9]-|-[A-Z0-9])[\w-]*"): box
  show regex("(DOI )?\b\d+\.\d+/[^\s,]+"): box

  show strong: it => [\*#it.body\*]
  show emph: it => [\_#it.body\_]
  // URLs that fit on a line are never split (like xml2rfc, which moves them
  // to the next line); longer ones break wherever Typst allows.
  show link: set text(fill: link-fill)
  show link: it => {
    if type(it.dest) == str and _len(_str(it.body)) <= columns - indent { box(it) } else { it }
  }
  show raw: set text(font: font, size: font-size)
  show raw.where(block: true): it => artwork(it.text)

  set list(marker: bullets, indent: 0pt, body-indent: 2 * cw)
  set enum(numbering: "1.", indent: 0pt, body-indent: 2 * cw, number-align: start)
  show terms: it => {
    let sp = if it.tight { leading } else { blank }
    block(for (i, item) in it.children.enumerate() {
      block(above: if i == 0 { 0pt } else { sp }, below: 0pt, {
        block(below: leading, sticky: true, item.term)
        block(above: leading, pad(left: indent * cw, item.description))
      })
    })
  }

  set heading(numbering: "1.1.")
  show heading: set text(size: size, weight: "regular")
  show heading: it => block(above: blank, below: blank, sticky: true,
    pad(left: -indent * cw, context {
      let label = _heading-label(it)
      let prefix = if label == "" { "" } else { label + "  " }
      par(hanging-indent: _len(prefix) * cw, prefix + it.body)
    }))

  show figure: set align(left)
  show figure.where(kind: "rfc-reference"): it => block(it.body)
  show figure: it => {
    if it.kind == "rfc-reference" or it.caption == none { return it }
    let cap = _str(it.supplement) + " " + it.counter.display(it.numbering) + ": " + _str(it.caption.body)
    set block(breakable: it.kind == "rfc-figure" and it.body.at("breakable", default: false))
    block({
      it.body
      block(above: blank, _grid-lines((_spaces(indent + _center-pos(cap, columns - indent, true)) + cap,)))
    })
  }

  show ref: it => {
    let r = _ref-target(it.target)
    if r == none { return it }
    let (el, t) = r
    link(el.location(), t)
  }

  // ---- Page 1 front matter -------------------------------------------------
  let fl = if draft != none {
    let l = (workgroup, "Internet-Draft")
    if obsoletes != none { l.push("Obsoletes: " + obsoletes + " (if approved)") }
    if updates != none { l.push("Updates: " + updates + " (if approved)") }
    l + ("Intended status: " + category, "Expires: " + expires)
  } else {
    let l = (stream, "Request for Comments: " + number)
    if obsoletes != none { l.push("Obsoletes: " + obsoletes) }
    if updates != none { l.push("Updates: " + updates) }
    l.push("Category: " + category)
    if issn != none { l.push("ISSN: " + issn) }
    l
  }
  let names = authors-front.map(a => if type(a) == array { a } else { (a,) }).flatten()
  let fdate = if front-date != auto { front-date }
    else if draft != none { full-date } else { month-year }
  let fr = names + if fdate != none { (fdate,) } else { () }
  // auto keeps the default lines; a function edits them; an array replaces them.
  let column(v, default) = {
    let v = if v == auto { default } else if type(v) == function { v(default) } else { v }
    v.map(_str)
  }
  let fl = column(front-left, fl)
  let fr = column(front-right, fr)
  let subtitle = if subtitle == auto { draft } else { subtitle }

  let rows = calc.max(fl.len(), fr.len())
  // Page 1 has no running header, so the front block starts on line 1.
  v(-3 * line)
  let front = range(rows).map(i => _lcr(fl.at(i, default: ""), "", fr.at(i, default: ""), columns))
  _grid-lines(front)

  let title-lines = _str(title).split("\n")
  if subtitle != none { title-lines += _str(subtitle).split("\n") }
  block(above: 3 * line - size,
    _grid-lines(title-lines.map(t => _spaces(_center-pos(t.trim(), columns, false)) + t.trim())))

  body
}
