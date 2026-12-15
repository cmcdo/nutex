/* Named parameters of TeX82, e-TeX and pdfTeX (INT, DIMEN, GLUE, MUGLUE and TOKS regions).
 * X(identifier, name, default, set) where set is 0 = TeX82, 1 = e-TeX (extended mode only),
 * 2 = pdfTeX (those XeTeX has too stay in a Unicode document, prims.c), 3 = XeTeX (Unicode documents, extended mode only).
 * Defaults are INITEX's; dimensions are in scaled points. */
#ifndef NUTEX_TEX_PARAMS_H
#define NUTEX_TEX_PARAMS_H

#define INT_PARAMS(X) \
    X(PRETOLERANCE, "pretolerance", 0, 0) X(TOLERANCE, "tolerance", 10000, 0) \
    X(LINEPENALTY, "linepenalty", 0, 0) X(HYPHENPENALTY, "hyphenpenalty", 0, 0) \
    X(EXHYPHENPENALTY, "exhyphenpenalty", 0, 0) X(CLUBPENALTY, "clubpenalty", 0, 0) \
    X(WIDOWPENALTY, "widowpenalty", 0, 0) X(DISPLAYWIDOWPENALTY, "displaywidowpenalty", 0, 0) \
    X(BROKENPENALTY, "brokenpenalty", 0, 0) X(BINOPPENALTY, "binoppenalty", 0, 0) \
    X(RELPENALTY, "relpenalty", 0, 0) X(PREDISPLAYPENALTY, "predisplaypenalty", 0, 0) \
    X(POSTDISPLAYPENALTY, "postdisplaypenalty", 0, 0) X(INTERLINEPENALTY, "interlinepenalty", 0, 0) \
    X(DOUBLEHYPHENDEMERITS, "doublehyphendemerits", 0, 0) X(FINALHYPHENDEMERITS, "finalhyphendemerits", 0, 0) \
    X(ADJDEMERITS, "adjdemerits", 0, 0) X(MAG, "mag", 1000, 0) \
    X(DELIMITERFACTOR, "delimiterfactor", 0, 0) X(LOOSENESS, "looseness", 0, 0) \
    X(TIME, "time", 0, 0) X(DAY, "day", 0, 0) X(MONTH, "month", 0, 0) X(YEAR, "year", 0, 0) \
    X(SHOWBOXBREADTH, "showboxbreadth", 0, 0) X(SHOWBOXDEPTH, "showboxdepth", 0, 0) \
    X(HBADNESS, "hbadness", 0, 0) X(VBADNESS, "vbadness", 0, 0) X(PAUSING, "pausing", 0, 0) \
    X(TRACINGONLINE, "tracingonline", 0, 0) X(TRACINGMACROS, "tracingmacros", 0, 0) \
    X(TRACINGSTATS, "tracingstats", 0, 0) X(TRACINGPARAGRAPHS, "tracingparagraphs", 0, 0) \
    X(TRACINGPAGES, "tracingpages", 0, 0) X(TRACINGOUTPUT, "tracingoutput", 0, 0) \
    X(TRACINGLOSTCHARS, "tracinglostchars", 0, 0) X(TRACINGCOMMANDS, "tracingcommands", 0, 0) \
    X(TRACINGRESTORES, "tracingrestores", 0, 0) X(UCHYPH, "uchyph", 0, 0) \
    X(OUTPUTPENALTY, "outputpenalty", 0, 0) X(MAXDEADCYCLES, "maxdeadcycles", 25, 0) \
    X(HANGAFTER, "hangafter", 1, 0) X(FLOATINGPENALTY, "floatingpenalty", 0, 0) \
    X(GLOBALDEFS, "globaldefs", 0, 0) X(FAM, "fam", 0, 0) \
    X(ESCAPECHAR, "escapechar", '\\', 0) X(DEFAULTHYPHENCHAR, "defaulthyphenchar", 0, 0) \
    X(DEFAULTSKEWCHAR, "defaultskewchar", 0, 0) X(ENDLINECHAR, "endlinechar", 13, 0) \
    X(NEWLINECHAR, "newlinechar", 0, 0) X(LANGUAGE, "language", 0, 0) \
    X(LEFTHYPHENMIN, "lefthyphenmin", 0, 0) X(RIGHTHYPHENMIN, "righthyphenmin", 0, 0) \
    X(HOLDINGINSERTS, "holdinginserts", 0, 0) X(ERRORCONTEXTLINES, "errorcontextlines", 0, 0) \
    X(TRACINGASSIGNS, "tracingassigns", 0, 1) X(TRACINGGROUPS, "tracinggroups", 0, 1) \
    X(TRACINGIFS, "tracingifs", 0, 1) X(TRACINGSCANTOKENS, "tracingscantokens", 0, 1) \
    X(TRACINGNESTING, "tracingnesting", 0, 1) X(PREDISPLAYDIRECTION, "predisplaydirection", 0, 1) \
    X(LASTLINEFIT, "lastlinefit", 0, 1) X(SAVINGVDISCARDS, "savingvdiscards", 0, 1) \
    X(SAVINGHYPHCODES, "savinghyphcodes", 0, 1) X(TEXXETSTATE, "TeXXeTstate", 0, 1) \
    X(PDFOUTPUT, "pdfoutput", 0, 2) X(PDFCOMPRESSLEVEL, "pdfcompresslevel", 9, 2) \
    X(PDFDECIMALDIGITS, "pdfdecimaldigits", 3, 2) X(PDFIMAGERESOLUTION, "pdfimageresolution", 72, 2) \
    X(PDFPKRESOLUTION, "pdfpkresolution", 0, 2) X(PDFTRACINGFONTS, "pdftracingfonts", 0, 2) \
    X(PDFUNIQUERESNAME, "pdfuniqueresname", 0, 2) X(PDFADJUSTSPACING, "pdfadjustspacing", 0, 2) \
    X(PDFPROTRUDECHARS, "pdfprotrudechars", 0, 2) X(PDFMINORVERSION, "pdfminorversion", 4, 2) \
    X(PDFOBJCOMPRESSLEVEL, "pdfobjcompresslevel", 0, 2) X(PDFGENTOUNICODE, "pdfgentounicode", 0, 2) \
    X(PDFINCLUSIONCOPYFONTS, "pdfinclusioncopyfonts", 0, 2) X(PDFINCLUSIONERRORLEVEL, "pdfinclusionerrorlevel", 0, 2) \
    X(PDFDRAFTMODE, "pdfdraftmode", 0, 2) X(PDFINFOOMITDATE, "pdfinfoomitdate", 0, 2) \
    X(PDFSUPPRESSPTEXINFO, "pdfsuppressptexinfo", 0, 2) X(PDFIMAGEHICOLOR, "pdfimagehicolor", 1, 2) \
    X(PDFIMAGEAPPLYGAMMA, "pdfimageapplygamma", 0, 2) X(PDFGAMMA, "pdfgamma", 1000, 2) \
    X(PDFIMAGEGAMMA, "pdfimagegamma", 2200, 2) X(PDFSUPPRESSWARNINGDUPDEST, "pdfsuppresswarningdupdest", 0, 2) \
    X(PDFSUPPRESSWARNINGDUPMAP, "pdfsuppresswarningdupmap", 0, 2) \
    X(PDFSUPPRESSWARNINGPAGEGROUP, "pdfsuppresswarningpagegroup", 0, 2) X(PDFMOVECHARS, "pdfmovechars", 0, 2) \
    X(PDFPREPENDKERN, "pdfprependkern", 0, 2) X(PDFAPPENDKERN, "pdfappendkern", 0, 2) X(PDFADJUSTINTERWORDGLUE, "pdfadjustinterwordglue", 0, 2) \
    X(PDFPAGEBOX, "pdfpagebox", 0, 2) X(PDFMAJORVERSION, "pdfmajorversion", 1, 2) \
    X(PDFFORCEPAGEBOX, "pdfforcepagebox", 0, 2) X(PDFOPTIONALWAYSUSEPDFPAGEBOX, "pdfoptionalwaysusepdfpagebox", 0, 2) \
    X(PDFOPTIONPDFINCLUSIONERRORLEVEL, "pdfoptionpdfinclusionerrorlevel", 0, 2) X(PDFOMITINFODICT, "pdfomitinfodict", 0, 2) \
    X(PDFOMITPROCSET, "pdfomitprocset", 0, 2) \
    X(SHOWSTREAM, "showstream", -1, 2) X(PARTOKENCONTEXT, "partokencontext", 0, 2) X(IGNOREPRIMITIVEERROR, "ignoreprimitiveerror", 0, 2) X(TRACINGSTACKLEVELS, "tracingstacklevels", 0, 2) X(SYNCTEX, "synctex", 0, 2) \
    X(XETEXUSEGLYPHMETRICS, "XeTeXuseglyphmetrics", 0, 3) X(XETEXINTERCHARTOKENSTATE, "XeTeXinterchartokenstate", 0, 3) \
    X(XETEXDASHBREAKSTATE, "XeTeXdashbreakstate", 0, 3) X(XETEXINPUTNORMALIZATION, "XeTeXinputnormalization", 0, 3) \
    X(XETEXTRACINGFONTS, "XeTeXtracingfonts", 0, 3) X(XETEXINTERWORDSPACESHAPING, "XeTeXinterwordspaceshaping", 0, 3) \
    X(XETEXGENERATEACTUALTEXT, "XeTeXgenerateactualtext", 0, 3) X(XETEXHYPHENATABLELENGTH, "XeTeXhyphenatablelength", 63, 3) \
    X(XETEXUPWARDSMODE, "XeTeXupwardsmode", 0, 3) X(XETEXPROTRUDECHARS, "XeTeXprotrudechars", 0, 3) \
    X(XETEXLINEBREAKPENALTY, "XeTeXlinebreakpenalty", 0, 3) X(SUPPRESSFONTNOTFOUNDERROR, "suppressfontnotfounderror", 0, 3)

#define DIMEN_PARAMS(X) \
    X(PARINDENT, "parindent", 0, 0) X(MATHSURROUND, "mathsurround", 0, 0) \
    X(LINESKIPLIMIT, "lineskiplimit", 0, 0) X(HSIZE, "hsize", 0, 0) X(VSIZE, "vsize", 0, 0) \
    X(MAXDEPTH, "maxdepth", 0, 0) X(SPLITMAXDEPTH, "splitmaxdepth", 0, 0) \
    X(BOXMAXDEPTH, "boxmaxdepth", 0, 0) X(HFUZZ, "hfuzz", 0, 0) X(VFUZZ, "vfuzz", 0, 0) \
    X(DELIMITERSHORTFALL, "delimitershortfall", 0, 0) X(NULLDELIMITERSPACE, "nulldelimiterspace", 0, 0) \
    X(SCRIPTSPACE, "scriptspace", 0, 0) X(PREDISPLAYSIZE, "predisplaysize", 0, 0) \
    X(DISPLAYWIDTH, "displaywidth", 0, 0) X(DISPLAYINDENT, "displayindent", 0, 0) \
    X(OVERFULLRULE, "overfullrule", 0, 0) X(HANGINDENT, "hangindent", 0, 0) \
    X(HOFFSET, "hoffset", 0, 0) X(VOFFSET, "voffset", 0, 0) X(EMERGENCYSTRETCH, "emergencystretch", 0, 0) \
    X(PDFHORIGIN, "pdfhorigin", 4736287, 2) X(PDFVORIGIN, "pdfvorigin", 4736287, 2) \
    X(PDFPAGEWIDTH, "pdfpagewidth", 0, 2) X(PDFPAGEHEIGHT, "pdfpageheight", 0, 2) \
    X(PDFLINKMARGIN, "pdflinkmargin", 0, 2) X(PDFDESTMARGIN, "pdfdestmargin", 0, 2) \
    X(PDFTHREADMARGIN, "pdfthreadmargin", 0, 2) X(PDFPXDIMEN, "pdfpxdimen", 65782, 2) \
    X(PDFFIRSTLINEHEIGHT, "pdffirstlineheight", -65536000, 2) X(PDFEACHLINEHEIGHT, "pdfeachlineheight", -65536000, 2) \
    X(PDFEACHLINEDEPTH, "pdfeachlinedepth", -65536000, 2) X(PDFLASTLINEDEPTH, "pdflastlinedepth", -65536000, 2) \
    X(PDFIGNOREDDIMEN, "pdfignoreddimen", -65536000, 2)

#define GLUE_PARAMS(X) \
    X(LINESKIP, "lineskip", 0, 0) X(BASELINESKIP, "baselineskip", 0, 0) X(PARSKIP, "parskip", 0, 0) \
    X(ABOVEDISPLAYSKIP, "abovedisplayskip", 0, 0) X(BELOWDISPLAYSKIP, "belowdisplayskip", 0, 0) \
    X(ABOVEDISPLAYSHORTSKIP, "abovedisplayshortskip", 0, 0) X(BELOWDISPLAYSHORTSKIP, "belowdisplayshortskip", 0, 0) \
    X(LEFTSKIP, "leftskip", 0, 0) X(RIGHTSKIP, "rightskip", 0, 0) X(TOPSKIP, "topskip", 0, 0) \
    X(SPLITTOPSKIP, "splittopskip", 0, 0) X(TABSKIP, "tabskip", 0, 0) X(SPACESKIP, "spaceskip", 0, 0) \
    X(XSPACESKIP, "xspaceskip", 0, 0) X(PARFILLSKIP, "parfillskip", 0, 0) \
    X(XETEXLINEBREAKSKIP, "XeTeXlinebreakskip", 0, 3)

#define MUGLUE_PARAMS(X) \
    X(THINMUSKIP, "thinmuskip", 0, 0) X(MEDMUSKIP, "medmuskip", 0, 0) X(THICKMUSKIP, "thickmuskip", 0, 0)

#define TOKS_PARAMS(X) \
    X(OUTPUT, "output", 0, 0) X(EVERYPAR, "everypar", 0, 0) X(EVERYMATH, "everymath", 0, 0) \
    X(EVERYDISPLAY, "everydisplay", 0, 0) X(EVERYHBOX, "everyhbox", 0, 0) X(EVERYVBOX, "everyvbox", 0, 0) \
    X(EVERYJOB, "everyjob", 0, 0) X(EVERYCR, "everycr", 0, 0) X(ERRHELP, "errhelp", 0, 0) \
    X(EVERYEOF, "everyeof", 0, 1) X(PDFPAGESATTR, "pdfpagesattr", 0, 2) X(PDFPAGEATTR, "pdfpageattr", 0, 2) \
    X(PDFPAGERESOURCES, "pdfpageresources", 0, 2) X(PDFPKMODE, "pdfpkmode", 0, 2)

#endif
