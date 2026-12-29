#include "html.h"
#include "style.h"
#include <functional>
#include <algorithm>
#ifndef WINCE
#include <locale>
#endif

litehtml::string_map litehtml::style::m_valid_values;

void litehtml::style::init_valid_values()
{
	if(m_valid_values.empty())
	{
		m_valid_values[_t("white-space")] = white_space_strings;
	}
}

litehtml::style::style()
{
	m_cur_specificity = inline_style_specificity;
	init_valid_values();
}

litehtml::style::style( const style& val )
{
	m_properties = val.m_properties;
	m_cur_specificity = val.m_cur_specificity;
}

litehtml::style::~style()
{

}

void litehtml::style::parse( const tchar_t* txt, const tchar_t* baseurl )
{
	/* CSS comments are equivalent to whitespace. Leaving them in makes a
	 * declaration that follows a trailing comment parse with the comment
	 * glued onto its property name, silently dropping it. */
	tstring clean;
	for(const tchar_t* p = txt; *p; )
	{
		if(p[0] == _t('/') && p[1] == _t('*'))
		{
			const tchar_t* e = p + 2;
			while(*e && !(e[0] == _t('*') && e[1] == _t('/'))) e++;
			p = *e ? e + 2 : e;
			clean += _t(' ');
			continue;
		}
		clean += *p++;
	}
	std::vector<tstring> properties;
	/* Native CSS nesting: a rule's declaration block can contain nested rules
	 * (`&:hover {...}`, `&::scroll-button(*) {...}`). A naive split on ';'
	 * cuts through the nested block's braces and parses its declarations as
	 * the parent's own -- Pinterest's "More winning ideas" carousel lost its
	 * display:flex to a nested scroll-button's display:inline-block exactly
	 * this way (the nested decl is later, and same-rule ties go to the later
	 * declaration). Split only at brace depth 0, outside quotes; a '{' at
	 * depth 0 opens a nested rule whose selector is the text accumulated so
	 * far (discard it) and whose body runs to the matching '}'. Nested styles
	 * are dropped, not merged -- full nested-rule recovery is separate. */
	{
		int depth = 0;
		int paren = 0;
		tchar_t quote = 0;
		tstring cur;
		for(size_t i = 0; i < clean.length(); i++)
		{
			tchar_t c = clean[i];
			if(quote)
			{
				if(depth == 0) cur += c;
				if(c == quote) quote = 0;
				continue;
			}
			if(c == _t('"') || c == _t('\'')) { quote = c; if(depth == 0) cur += c; continue; }
			if(c == _t('{')) { if(depth == 0) cur.clear(); depth++; continue; }   /* nested rule: drop its selector (depth 0), then descend; depth++ (not =1) so a deeper block does not collapse the level count and leak its trailing decls into the parent */
			if(c == _t('}')) { if(depth > 0) { depth--; if(depth == 0) cur.clear(); } continue; }
			if(depth > 0) continue;                                   /* nested rule body: drop */
			/* A ';' inside a functional token belongs to the token, not the
			 * declaration list: unquoted url(data:image/png;base64,...) data
			 * URIs carry one, and splitting there truncated the value to
			 * "url(data:image/png" (no closing paren -> parse_css_url found
			 * nothing), so Wikimedia's .vector-icon 1x1 transparent PNG
			 * placeholder mask was never queued and the icon span painted as
			 * a solid square. Parens only nest inside url()/functions at
			 * declaration level, so a plain depth count is safe here. */
			if(c == _t('(')) { paren++; cur += c; continue; }
			if(c == _t(')')) { if(paren > 0) paren--; cur += c; continue; }
			if(c == _t(';') && paren == 0)
			{
				if(cur.find_first_not_of(_t(" \t\r\n")) != tstring::npos) properties.push_back(cur);
				cur.clear();
				continue;
			}
			cur += c;
		}
		if(cur.find_first_not_of(_t(" \t\r\n")) != tstring::npos) properties.push_back(cur);
	}

	for(std::vector<tstring>::const_iterator i = properties.begin(); i != properties.end(); i++)
	{
		parse_property(*i, baseurl);
	}
}

void litehtml::style::parse_property( const tstring& txt, const tchar_t* baseurl )
{
	tstring::size_type pos = txt.find_first_of(_t(":"));
	if(pos != tstring::npos)
	{
		tstring name	= txt.substr(0, pos);
		tstring val	= txt.substr(pos + 1);

		trim(name);
		trim(val);
		/* Custom property names are case-sensitive per spec (--fgColor-default
		 * != --fgcolor-default); lowercasing them broke every var() reference
		 * written with the original case (GitHub's theme tokens). */
		if(!(name.length() > 2 && name[0] == _t('-') && name[1] == _t('-')))
		{
			lcase(name);
		}

		if(!name.empty() && !val.empty())
		{
			/* Only a top-level '!' starts the !important suffix. CDN URLs
			 * commonly contain '!!' inside an unquoted url(...), and quoted
			 * strings/data URIs may contain '!' as ordinary value text too. */
			tstring::size_type bang = tstring::npos;
			int paren = 0;
			tchar_t quote = 0;
			bool escaped = false;
			for(tstring::size_type i = 0; i < val.length(); i++)
			{
				tchar_t c = val[i];
				if(escaped)
				{
					escaped = false;
					continue;
				}
				if(c == _t('\\'))
				{
					escaped = true;
					continue;
				}
				if(quote)
				{
					if(c == quote) quote = 0;
					continue;
				}
				if(c == _t('"') || c == _t('\''))
				{
					quote = c;
					continue;
				}
				if(c == _t('(')) paren++;
				else if(c == _t(')') && paren > 0) paren--;
				else if(c == _t('!') && paren == 0)
				{
					bang = i;
					break;
				}
			}
			if(bang == tstring::npos)
			{
				add_property(name.c_str(), val.c_str(), baseurl, false);
			}
			else
			{
				tstring main_val = val.substr(0, bang);
				tstring priority = val.substr(bang + 1);
				trim(main_val);
				trim(priority);
				lcase(priority);
				add_property(name.c_str(), main_val.c_str(), baseurl, priority == _t("important"));
			}
		}
	}
}

void litehtml::style::combine( const litehtml::style& src, const selector_specificity& spec )
{
	/* Every property copied from src belongs to the same rule, so they all
	 * cascade at that rule's specificity; add_parsed_property reads it from
	 * m_cur_specificity. */
	m_cur_specificity = spec;
	/* A rule that still holds a raw `font`/`flex` shorthand (deferred by
	 * add_property because it contained a var()) supersedes every longhand
	 * that earlier rules put here, exactly as parse_short_font would have if
	 * the value had been tokenisable. Drop them first so that only longhands
	 * from later rules survive to override the expanded shorthand. */
	props_map::const_iterator sh = src.m_properties.find(_t("font"));
	if(sh != src.m_properties.end())
	{
		remove_property(_t("font-style"),	sh->second.m_important);
		remove_property(_t("font-variant"),	sh->second.m_important);
		remove_property(_t("font-weight"),	sh->second.m_important);
		remove_property(_t("font-size"),		sh->second.m_important);
		remove_property(_t("line-height"),	sh->second.m_important);
		remove_property(_t("font-family"),	sh->second.m_important);
	}
	sh = src.m_properties.find(_t("flex"));
	if(sh != src.m_properties.end())
	{
		remove_property(_t("flex-grow"),   sh->second.m_important);
		remove_property(_t("flex-shrink"), sh->second.m_important);
		remove_property(_t("flex-basis"),  sh->second.m_important);
	}
	for(props_map::const_iterator i = src.m_properties.begin(); i != src.m_properties.end(); i++)
	{
		add_parsed_property(i->first.c_str(), i->second.m_value.c_str(), i->second.m_important);
	}
}

void litehtml::style::add_property( const tchar_t* name, const tchar_t* val, const tchar_t* baseurl, bool important, const selector_specificity& spec )
{
	/* Start a new declaration context. The four-argument worker deliberately
	 * preserves this value while recursively expanding shorthands. */
	m_cur_specificity = spec;
	add_property(name, val, baseurl, important);
}

void litehtml::style::add_property( const tchar_t* name, const tchar_t* val, const tchar_t* baseurl, bool important )
{
	if(!name || !val)
	{
		return;
	}

	/* A `color` declaration carrying light-dark() is a parse error in an
	 * engine without light-dark support (the csstools polyfill emits it as
	 * the unconditional progressive-enhancement twin of the var() toggle
	 * form). Drop it here so the earlier var()-toggle declaration keeps the
	 * cascade slot; web_color::from_string would otherwise alpha-0 the value
	 * and erase the text (MDN's inline <code> labels). */
	if(!t_strcmp(name, _t("color")) && t_strstr(val, _t("light-dark(")) != nullptr)
	{
		return;
	}

	// Expand the text-edge shorthand before cascading the longhands.
	if(!t_strcmp(name, _t("text-box")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" \t"));
		tstring trim, edge;
		for(const auto& token : tokens)
		{
			if(token == _t("trim-start") || token == _t("trim-end") ||
			   token == _t("trim-both") || token == _t("none"))
				trim = token;
			else if(token != _t("normal"))
				edge += (edge.empty() ? _t("") : _t(" ")) + token;
		}
		if(trim.empty()) trim = edge.empty() ? _t("none") : _t("trim-both");
		add_property(_t("text-box-trim"), trim.c_str(), baseurl, important);
		add_property(_t("text-box-edge"), edge.empty() ? _t("auto") : edge.c_str(), baseurl, important);
		return;
	}

	/* Map CSS logical box properties onto their physical equivalents for the
	 * only supported writing mode (horizontal-tb / ltr). Modern stylesheets
	 * space flex rows with e.g. "li + li { margin-inline-start: .5rem }"; the
	 * logical name is otherwise unknown here and silently dropped, which
	 * leaves the w3.org global nav items butted together. */
	if(!t_strcmp(name, _t("margin-inline-start")))
	{
		name = _t("margin-left");
	} else
	if(!t_strcmp(name, _t("margin-inline-end")))
	{
		name = _t("margin-right");
	} else
	if(!t_strcmp(name, _t("margin-block-start")))
	{
		name = _t("margin-top");
	} else
	if(!t_strcmp(name, _t("margin-block-end")))
	{
		name = _t("margin-bottom");
	} else
	if(!t_strcmp(name, _t("padding-inline-start")))
	{
		name = _t("padding-left");
	} else
	if(!t_strcmp(name, _t("padding-inline-end")))
	{
		name = _t("padding-right");
	} else
	if(!t_strcmp(name, _t("padding-block-start")))
	{
		name = _t("padding-top");
	} else
	if(!t_strcmp(name, _t("padding-block-end")))
	{
		name = _t("padding-bottom");
	} else
	/* Logical sizing properties: w3.org sizes its border-trick chevrons with
	 * block-size/inline-size; unmapped they would parse to a 0x0 box and the
	 * chevron borders would never show. */
	if(!t_strcmp(name, _t("inline-size")))
	{
		name = _t("width");
	} else
	if(!t_strcmp(name, _t("block-size")))
	{
		name = _t("height");
	} else
	if(!t_strcmp(name, _t("min-inline-size")))
	{
		name = _t("min-width");
	} else
	if(!t_strcmp(name, _t("max-inline-size")))
	{
		name = _t("max-width");
	} else
	if(!t_strcmp(name, _t("min-block-size")))
	{
		name = _t("min-height");
	} else
	if(!t_strcmp(name, _t("max-block-size")))
	{
		name = _t("max-height");
	} else
	/* Logical offsets: apple.com centres its hero art with
	 * "inset-inline-start:50%; transform:translate(-50%)"; unmapped the
	 * absolute box keeps left:auto and the artwork lands off to one side. */
	if(!t_strcmp(name, _t("inset-inline-start")))
	{
		name = _t("left");
	} else
	if(!t_strcmp(name, _t("inset-inline-end")))
	{
		name = _t("right");
	} else
	if(!t_strcmp(name, _t("inset-block-start")))
	{
		name = _t("top");
	} else
	if(!t_strcmp(name, _t("inset-block-end")))
	{
		name = _t("bottom");
	} else
	/* The engine has a single overflow; per css-overflow-3 when one axis is
	 * non-visible the other computes to auto anyway, so a non-visible axis
	 * value stands for the whole box. A bare 'overflow-x/y:visible' is left
	 * alone so it cannot undo an earlier 'overflow:hidden'. Unmapped, the
	 * longhand was dropped and workspace.google.com's page wrapper
	 * (overflow-y:hidden) never became a BFC, letting the hero's 64px
	 * header margin collapse all the way out through <body>. */
	if(!t_strcmp(name, _t("overflow-x")) || !t_strcmp(name, _t("overflow-y")))
	{
		if(!t_strcasecmp(val, _t("visible")))
		{
			return;
		}
		name = _t("overflow");
	} else
	if(!t_strcmp(name, _t("margin-inline")) || !t_strcmp(name, _t("padding-inline")) ||
	   !t_strcmp(name, _t("margin-block")) || !t_strcmp(name, _t("padding-block")) ||
	   !t_strcmp(name, _t("inset-inline")) || !t_strcmp(name, _t("inset-block")))
	{
		const tchar_t* a;
		const tchar_t* b;
		if(!t_strcmp(name, _t("margin-inline")))
		{
			a = _t("margin-left"); b = _t("margin-right");
		} else
		if(!t_strcmp(name, _t("padding-inline")))
		{
			a = _t("padding-left"); b = _t("padding-right");
		} else
		if(!t_strcmp(name, _t("margin-block")))
		{
			a = _t("margin-top"); b = _t("margin-bottom");
		} else
		if(!t_strcmp(name, _t("inset-inline")))
		{
			a = _t("left"); b = _t("right");
		} else
		if(!t_strcmp(name, _t("inset-block")))
		{
			a = _t("top"); b = _t("bottom");
		} else
		{
			a = _t("padding-top"); b = _t("padding-bottom");
		}
		string_vector tokens;
		/* Split on spaces OUTSIDE parentheses only: apple.com's buttons set
		 * "padding-inline:calc(var(--sk-button-padding-horizontal) - var(--sk-button-border-width))",
		 * a SINGLE value whose calc() contains spaces. A naive space split
		 * shredded it into unbalanced fragments ("calc(var(--x)", "-",
		 * "var(--y))") that all parse to zero, leaving the pill with no
		 * horizontal padding so the label touched the rounded ends. */
		{
			tstring cur;
			int depth = 0;
			for(const tchar_t* p = val; ; p++)
			{
				tchar_t c = *p;
				if(c == _t('(')) depth++;
				else if(c == _t(')')) depth--;
				if(c == 0 || (depth == 0 && (c == _t(' ') || c == _t('\t'))))
				{
					if(!cur.empty())
					{
						tokens.push_back(cur);
						cur.clear();
					}
					if(c == 0) break;
					continue;
				}
				cur += c;
			}
		}
		if(tokens.empty()) return;
		add_property(a, tokens[0].c_str(), baseurl, important);
		add_property(b, (tokens.size() >= 2 ? tokens[1] : tokens[0]).c_str(), baseurl, important);
		return;
	}

	// Add baseurl for background image 
	if(	!t_strcmp(name, _t("background-image")))
	{
		add_parsed_property(name, val, important);
		if(baseurl)
		{
			add_parsed_property(_t("background-image-baseurl"), baseurl, important);
		}
	} else

	// Parse border spacing properties 
	if(	!t_strcmp(name, _t("border-spacing")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() == 1)
		{
			add_property(_t("-litehtml-border-spacing-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("-litehtml-border-spacing-y"), tokens[0].c_str(), baseurl, important);
		} else if(tokens.size() == 2)
		{
			add_property(_t("-litehtml-border-spacing-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("-litehtml-border-spacing-y"), tokens[1].c_str(), baseurl, important);
		}
	} else

	// Parse borders shorthand properties 

	if(	!t_strcmp(name, _t("border")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		int idx;
		tstring str;
		for(string_vector::const_iterator tok = tokens.begin(); tok != tokens.end(); tok++)
		{
			idx = value_index(tok->c_str(), border_style_strings, -1);
			if(idx >= 0)
			{
				add_property(_t("border-left-style"), tok->c_str(), baseurl, important);
				add_property(_t("border-right-style"), tok->c_str(), baseurl, important);
				add_property(_t("border-top-style"), tok->c_str(), baseurl, important);
				add_property(_t("border-bottom-style"), tok->c_str(), baseurl, important);
			} else
			{
				if (t_isdigit((*tok)[0]) || (*tok)[0] == _t('.') ||
					value_in_list((*tok), _t("thin;medium;thick")))
				{
					add_property(_t("border-left-width"), tok->c_str(), baseurl, important);
					add_property(_t("border-right-width"), tok->c_str(), baseurl, important);
					add_property(_t("border-top-width"), tok->c_str(), baseurl, important);
					add_property(_t("border-bottom-width"), tok->c_str(), baseurl, important);
				} 
				else
				{
					add_property(_t("border-left-color"), tok->c_str(), baseurl, important);
					add_property(_t("border-right-color"), tok->c_str(), baseurl, important);
					add_property(_t("border-top-color"), tok->c_str(), baseurl, important);
					add_property(_t("border-bottom-color"), tok->c_str(), baseurl, important);
				}
			}
		}
	} else if(	!t_strcmp(name, _t("outline"))	||
		!t_strcmp(name, _t("border-left"))	||
		!t_strcmp(name, _t("border-right"))	||
		!t_strcmp(name, _t("border-top"))	||
		!t_strcmp(name, _t("border-bottom")) )
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		int idx;
		tstring str;
		for(string_vector::const_iterator tok = tokens.begin(); tok != tokens.end(); tok++)
		{
			idx = value_index(tok->c_str(), border_style_strings, -1);
			if(idx >= 0)
			{
				str = name;
				str += _t("-style");
				add_property(str.c_str(), tok->c_str(), baseurl, important);
			} else
			{
				if(web_color::is_color(tok->c_str()))
				{
					str = name;
					str += _t("-color");
					add_property(str.c_str(), tok->c_str(), baseurl, important);
				} else
				{
					str = name;
					str += _t("-width");
					add_property(str.c_str(), tok->c_str(), baseurl, important);
				}
			}
		}
	} else 

	// Parse border radius shorthand properties 
	if(!t_strcmp(name, _t("border-bottom-left-radius")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() >= 2)
		{
			add_property(_t("border-bottom-left-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"), tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 1)
		{
			add_property(_t("border-bottom-left-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"), tokens[0].c_str(), baseurl, important);
		}

	} else if(!t_strcmp(name, _t("border-bottom-right-radius")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() >= 2)
		{
			add_property(_t("border-bottom-right-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"), tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 1)
		{
			add_property(_t("border-bottom-right-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"), tokens[0].c_str(), baseurl, important);
		}

	} else if(!t_strcmp(name, _t("border-top-right-radius")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() >= 2)
		{
			add_property(_t("border-top-right-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"), tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 1)
		{
			add_property(_t("border-top-right-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"), tokens[0].c_str(), baseurl, important);
		}

	} else if(!t_strcmp(name, _t("border-top-left-radius")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() >= 2)
		{
			add_property(_t("border-top-left-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-left-radius-y"), tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 1)
		{
			add_property(_t("border-top-left-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-left-radius-y"), tokens[0].c_str(), baseurl, important);
		}

	} else 

	// Parse border-radius shorthand properties 
	if(!t_strcmp(name, _t("border-radius")))
	{
		string_vector tokens;
		split_string(val, tokens, _t("/"));
		if(tokens.size() == 1)
		{
			add_property(_t("border-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-radius-y"), tokens[0].c_str(), baseurl, important);
		} else if(tokens.size() >= 2)
		{
			add_property(_t("border-radius-x"), tokens[0].c_str(), baseurl, important);
			add_property(_t("border-radius-y"), tokens[1].c_str(), baseurl, important);
		}
	} else if(!t_strcmp(name, _t("border-radius-x")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() == 1)
		{
			add_property(_t("border-top-left-radius-x"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-x"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-x"),	tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-x"),	tokens[0].c_str(), baseurl, important);
		} else if(tokens.size() == 2)
		{
			add_property(_t("border-top-left-radius-x"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-x"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-x"),	tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-x"),	tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 3)
		{
			add_property(_t("border-top-left-radius-x"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-x"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-x"),	tokens[2].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-x"),	tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 4)
		{
			add_property(_t("border-top-left-radius-x"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-x"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-x"),	tokens[2].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-x"),	tokens[3].c_str(), baseurl, important);
		}
	} else if(!t_strcmp(name, _t("border-radius-y")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		if(tokens.size() == 1)
		{
			add_property(_t("border-top-left-radius-y"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"),	tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"),	tokens[0].c_str(), baseurl, important);
		} else if(tokens.size() == 2)
		{
			add_property(_t("border-top-left-radius-y"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"),	tokens[0].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"),	tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 3)
		{
			add_property(_t("border-top-left-radius-y"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"),	tokens[2].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"),	tokens[1].c_str(), baseurl, important);
		} else if(tokens.size() == 4)
		{
			add_property(_t("border-top-left-radius-y"),		tokens[0].c_str(), baseurl, important);
			add_property(_t("border-top-right-radius-y"),		tokens[1].c_str(), baseurl, important);
			add_property(_t("border-bottom-right-radius-y"),	tokens[2].c_str(), baseurl, important);
			add_property(_t("border-bottom-left-radius-y"),	tokens[3].c_str(), baseurl, important);
		}
	}
	

	// Parse list-style shorthand properties 
	if(!t_strcmp(name, _t("list-style")))
	{
		add_parsed_property(_t("list-style-type"),			_t("disc"),		important);
		add_parsed_property(_t("list-style-position"),		_t("outside"),	important);
		add_parsed_property(_t("list-style-image"),			_t(""),			important);
		add_parsed_property(_t("list-style-image-baseurl"),	_t(""),			important);

		string_vector tokens;
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		for(string_vector::iterator tok = tokens.begin(); tok != tokens.end(); tok++)
		{
			int idx = value_index(tok->c_str(), list_style_type_strings, -1);
			if(idx >= 0)
			{
				add_parsed_property(_t("list-style-type"), *tok, important);
			} else
			{
				idx = value_index(tok->c_str(), list_style_position_strings, -1);
				if(idx >= 0)
				{
					add_parsed_property(_t("list-style-position"), *tok, important);
				} else if(!t_strncmp(val, _t("url"), 3))
				{
					add_parsed_property(_t("list-style-image"), *tok, important);
					if(baseurl)
					{
						add_parsed_property(_t("list-style-image-baseurl"), baseurl, important);
					}
				}
			}
		}
	} else 

	// Add baseurl for background image 
	if(	!t_strcmp(name, _t("list-style-image")))
	{
		add_parsed_property(name, val, important);
		if(baseurl)
		{
			add_parsed_property(_t("list-style-image-baseurl"), baseurl, important);
		}
	} else
		
	// Parse background shorthand properties 
	if(!t_strcmp(name, _t("background")))
	{
		parse_short_background(val, baseurl, important);

	} else 
		
	// Parse margin and padding shorthand properties 
	if(!t_strcmp(name, _t("margin")) || !t_strcmp(name, _t("padding")))
	{
		string_vector tokens;
		/* Paren-aware: a calc()/min() stop must stay one token. */
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		if(tokens.size() >= 4)
		{
			add_parsed_property(tstring(name) + _t("-top"),		tokens[0], important);
			add_parsed_property(tstring(name) + _t("-right"),		tokens[1], important);
			add_parsed_property(tstring(name) + _t("-bottom"),	tokens[2], important);
			add_parsed_property(tstring(name) + _t("-left"),		tokens[3], important);
		} else if(tokens.size() == 3)
		{
			add_parsed_property(tstring(name) + _t("-top"),		tokens[0], important);
			add_parsed_property(tstring(name) + _t("-right"),		tokens[1], important);
			add_parsed_property(tstring(name) + _t("-left"),		tokens[1], important);
			add_parsed_property(tstring(name) + _t("-bottom"),	tokens[2], important);
		} else if(tokens.size() == 2)
		{
			add_parsed_property(tstring(name) + _t("-top"),		tokens[0], important);
			add_parsed_property(tstring(name) + _t("-bottom"),	tokens[0], important);
			add_parsed_property(tstring(name) + _t("-right"),		tokens[1], important);
			add_parsed_property(tstring(name) + _t("-left"),		tokens[1], important);
		} else if(tokens.size() == 1)
		{
			add_parsed_property(tstring(name) + _t("-top"),		tokens[0], important);
			add_parsed_property(tstring(name) + _t("-bottom"),	tokens[0], important);
			add_parsed_property(tstring(name) + _t("-right"),		tokens[0], important);
			add_parsed_property(tstring(name) + _t("-left"),		tokens[0], important);
		}
	} else

	/* inset shorthand: top/right/bottom/left with margin's 1-4 value rules.
	 * apple.com paints its card backgrounds with "::after{position:absolute;
	 * inset:0}" - unmapped, the pseudo kept all four offsets auto and sat as
	 * a 0x0 box under the card, so the tile had no fill at all. */
	if(!t_strcmp(name, _t("inset")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		if(tokens.empty()) return;
		const tstring& t = tokens[0];
		const tstring& r = tokens.size() >= 2 ? tokens[1] : tokens[0];
		const tstring& b = tokens.size() >= 3 ? tokens[2] : tokens[0];
		const tstring& l = tokens.size() >= 4 ? tokens[3] : r;
		add_parsed_property(_t("top"),    t, important);
		add_parsed_property(_t("right"),  r, important);
		add_parsed_property(_t("bottom"), b, important);
		add_parsed_property(_t("left"),   l, important);
	} else

	// flex shorthand: none | auto | initial | [<grow> <shrink>? || <basis>].
	// Expanded here so the cascade orders it against the longhands and so a
	// lone <length-percentage> (`flex:100%`, primer's PageLayout content) is
	// the BASIS and not a flex-grow of 100 - that read kept a 100%-basis item
	// on the header's line instead of wrapping it below (github.com body).
	if(!t_strcmp(name, _t("flex")))
	{
		/* A var() may expand to several tokens (`flex: var(--f)` with
		 * --f: 1 1 0%): keep the shorthand raw and let expand_css_functions
		 * re-enter here with the substituted value. Earlier longhands are
		 * dropped now so only later-cascade ones survive to override it. */
		if(t_strstr(val, _t("var(")))
		{
			remove_property(_t("flex-grow"),   important);
			remove_property(_t("flex-shrink"), important);
			remove_property(_t("flex-basis"),  important);
			add_parsed_property(name, val, important);
			return;
		}
		tstring grow = _t("1"), shrink = _t("1"), basis = _t("0%");
		if(!t_strcasecmp(val, _t("none")))			{ grow = _t("0"); shrink = _t("0"); basis = _t("auto"); }
		else if(!t_strcasecmp(val, _t("auto")))	{ basis = _t("auto"); }
		else if(!t_strcasecmp(val, _t("initial")))	{ grow = _t("0"); basis = _t("auto"); }
		else
		{
			string_vector tokens;
			split_string(val, tokens, _t(" "), _t(""), _t("("));
			int nums = 0;
			bool basis_seen = false;
			for(size_t i = 0; i < tokens.size(); i++)
			{
				const tstring& tk = tokens[i];
				if(tk.empty()) continue;
				bool numeric = true;
				for(size_t k = 0; k < tk.length(); k++)
				{
					tchar_t ch = tk[k];
					if(!((ch >= _t('0') && ch <= _t('9')) || ch == _t('.') || ch == _t('-') || ch == _t('+')))
					{ numeric = false; break; }
				}
				if(numeric && nums < 2)
				{
					if(nums == 0) grow = tk; else shrink = tk;
					nums++;
				} else if(!basis_seen)
				{
					basis = tk;
					basis_seen = true;
				}
			}
			if(nums == 0 && !basis_seen) return;   /* garbage: ignore the declaration */
		}
		add_parsed_property(_t("flex-grow"),   grow,   important);
		add_parsed_property(_t("flex-shrink"), shrink, important);
		add_parsed_property(_t("flex-basis"),  basis,  important);
	} else 

	// flex-flow shorthand: <flex-direction> || <flex-wrap>
	if(!t_strcmp(name, _t("flex-flow")))
	{
		string_vector tokens;
		split_string(val, tokens, _t(" "));
		tstring dir = _t("row"), wrap = _t("nowrap");
		for(size_t i = 0; i < tokens.size(); i++)
		{
			const tstring& tk = tokens[i];
			if(tk == _t("row") || tk == _t("row-reverse") || tk == _t("column") || tk == _t("column-reverse"))
				dir = tk;
			else if(tk == _t("wrap") || tk == _t("nowrap") || tk == _t("wrap-reverse"))
				wrap = tk;
		}
		add_parsed_property(_t("flex-direction"), dir,  important);
		add_parsed_property(_t("flex-wrap"),      wrap, important);
	} else 
		
		
	// Parse border-* shorthand properties 
	if(	!t_strcmp(name, _t("border-left")) || 
		!t_strcmp(name, _t("border-right")) ||
		!t_strcmp(name, _t("border-top"))  || 
		!t_strcmp(name, _t("border-bottom")))
	{
		parse_short_border(name, val, important);
	} else 
		
	// Parse border-width/style/color shorthand properties 
	if(	!t_strcmp(name, _t("border-width")) ||
		!t_strcmp(name, _t("border-style"))  ||
		!t_strcmp(name, _t("border-color")) )
	{
		string_vector nametokens;
		split_string(name, nametokens, _t("-"));

		string_vector tokens;
		/* Paren-aware: color-mix()/var() values hold spaces and commas that
		 * must not scatter across the four sides. */
		split_string(val, tokens, _t(" "), _t(""), _t("("));
		if(tokens.size() >= 4)
		{
			add_parsed_property(nametokens[0] + _t("-top-")		+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-right-")	+ nametokens[1],	tokens[1], important);
			add_parsed_property(nametokens[0] + _t("-bottom-")	+ nametokens[1],	tokens[2], important);
			add_parsed_property(nametokens[0] + _t("-left-")	+ nametokens[1],	tokens[3], important);
		} else if(tokens.size() == 3)
		{
			add_parsed_property(nametokens[0] + _t("-top-")		+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-right-")	+ nametokens[1],	tokens[1], important);
			add_parsed_property(nametokens[0] + _t("-left-")	+ nametokens[1],	tokens[1], important);
			add_parsed_property(nametokens[0] + _t("-bottom-")	+ nametokens[1],	tokens[2], important);
		} else if(tokens.size() == 2)
		{
			add_parsed_property(nametokens[0] + _t("-top-")		+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-bottom-")	+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-right-")	+ nametokens[1],	tokens[1], important);
			add_parsed_property(nametokens[0] + _t("-left-")	+ nametokens[1],	tokens[1], important);
		} else if(tokens.size() == 1)
		{
			add_parsed_property(nametokens[0] + _t("-top-")		+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-bottom-")	+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-right-")	+ nametokens[1],	tokens[0], important);
			add_parsed_property(nametokens[0] + _t("-left-")	+ nametokens[1],	tokens[0], important);
		}
	} else 
		
	// Parse font shorthand properties 
	if(!t_strcmp(name, _t("font")))
	{
		/* `font: var(--title, 600 1rem/1.5 -apple-system, ...)` (primer's Heading)
		 * cannot be tokenised until the var() is substituted, so keep it raw for
		 * expand_css_functions to re-enter here. Cascade order is preserved by
		 * dropping the longhands set BEFORE this declaration now: whatever
		 * longhand is still present when the shorthand finally expands must
		 * have come later in the cascade and correctly overrides it. */
		if(t_strstr(val, _t("var(")))
		{
			remove_property(_t("font-style"),	important);
			remove_property(_t("font-variant"),	important);
			remove_property(_t("font-weight"),	important);
			remove_property(_t("font-size"),		important);
			remove_property(_t("line-height"),	important);
			remove_property(_t("font-family"),	important);
			add_parsed_property(name, val, important);
			return;
		}
		parse_short_font(val, important);
	} else

	// grid-template shorthand, <track-list> / <track-list> form (the one the
	// vector-2022 skin uses: `grid-template:min-content 1fr min-content /
	// 12.25rem minmax(0,1fr)` is the ONLY column-width source at 1280px, so
	// without expanding it render_grid sees no tracks and collapses the
	// content column to 0). The string-areas form ('a b' 10px / ...) keeps
	// its raw value: grid-template-areas is normally declared separately and
	// splitting on '/' inside quoted areas would corrupt it.
	if(!t_strcmp(name, _t("grid-template")))
	{
		tstring v = val;
		trim(v);
		if(v.empty() || !t_strcasecmp(v.c_str(), _t("none")))
		{
			add_parsed_property(_t("grid-template-rows"),    _t("none"), important);
			add_parsed_property(_t("grid-template-columns"), _t("none"), important);
			add_parsed_property(_t("grid-template-areas"),   _t("none"), important);
			return;
		}
		if(v.find(_t('\'')) != tstring::npos || v.find(_t('"')) != tstring::npos)
		{
			add_parsed_property(name, val, important);
			return;
		}
		/* Paren-aware split ('(' passed as the quote char) so minmax(0,1fr)
		 * keeps its comma and no stray '/' inside a function is honoured. */
		string_vector halves;
		split_string(v, halves, _t("/"), _t(""), _t("("));
		if(halves.size() != 2)
		{
			add_parsed_property(name, val, important);
			return;
		}
		trim(halves[0]);
		trim(halves[1]);
		if(halves[0].empty() || halves[1].empty())
		{
			add_parsed_property(name, val, important);
			return;
		}
		/* The shorthand resets the unspecified sub-properties; areas are
		 * dropped here exactly as a browser would, and a later longhand
		 * grid-template-areas declaration in the same rule (the vector skin
		 * emits one) re-sets them through the normal cascade. */
		add_parsed_property(_t("grid-template-rows"),    halves[0], important);
		add_parsed_property(_t("grid-template-columns"), halves[1], important);
		remove_property(_t("grid-template-areas"), important);
	} else
	{
		add_parsed_property(name, val, important);
	}
}

void litehtml::style::parse_short_border( const tstring& prefix, const tstring& val, bool important )
{
	string_vector tokens;
	split_string(val, tokens, _t(" "), _t(""), _t("("));
	if(tokens.size() >= 3)
	{
		add_parsed_property(prefix + _t("-width"),	tokens[0], important);
		add_parsed_property(prefix + _t("-style"),	tokens[1], important);
		add_parsed_property(prefix + _t("-color"),	tokens[2], important);
	} else if(tokens.size() == 2)
	{
		if(isdigit((unsigned char)tokens[0][0]) || value_index(val.c_str(), border_width_strings) >= 0)
		{
			add_parsed_property(prefix + _t("-width"),	tokens[0], important);
			add_parsed_property(prefix + _t("-style"),	tokens[1], important);
		} else
		{
			add_parsed_property(prefix + _t("-style"),	tokens[0], important);
			add_parsed_property(prefix + _t("-color"),	tokens[1], important);
		}
	}
}

void litehtml::style::parse_short_background( const tstring& val, const tchar_t* baseurl, bool important )
{
	add_parsed_property(_t("background-color"),			_t("transparent"),	important);
	add_parsed_property(_t("background-image"),			_t(""),				important);
	add_parsed_property(_t("background-image-baseurl"), _t(""),				important);
	add_parsed_property(_t("background-repeat"),		_t("repeat"),		important);
	add_parsed_property(_t("background-origin"),		_t("padding-box"),	important);
	add_parsed_property(_t("background-clip"),			_t("border-box"),	important);
	add_parsed_property(_t("background-attachment"),	_t("scroll"),		important);
	/* The shorthand resets EVERY longhand; without a size reset a previous
	 * rule's cover/contain leaked into declarations that omit it. */
	add_parsed_property(_t("background-size"),			_t("auto"),			important);

	if(val == _t("none"))
	{
		return;
	}

	string_vector tokens;
	split_string(val, tokens, _t(" "), _t(""), _t("("));
	bool origin_found = false;
	/* <bg-position> / <bg-size>: the slash form is how every modern hero
	 * declares its scaling (apple.com paints the iPhone banner with
	 * "background:url(...) center/cover"). Unhandled, the size token fell
	 * through every branch below, the size stayed 'auto' and the bitmap
	 * tiled at natural size - a 3008px banner across a 1280px box. */
	bool size_open = false;
	int size_n = 0;
	tstring size_val;
	for(string_vector::iterator tok = tokens.begin(); tok != tokens.end(); tok++)
	{
		/* <bg-size> token(s) right after the slash (or after a bare first
		 * size token): lengths/percentages here must NOT reach the
		 * position accumulator below. */
		if(size_open && size_n < 2 &&
		   (value_in_list(tok->c_str(), _t("auto;cover;contain")) ||
			isdigit((unsigned char)(*tok)[0]) ||
			(*tok)[0] == _t('-') || (*tok)[0] == _t('.') || (*tok)[0] == _t('+')))
		{
			if(size_n) size_val += _t(" ");
			size_val += *tok;
			size_n++;
			continue;
		}
		size_open = false;

		if(tok->substr(0, 3) == _t("url"))
		{
			add_parsed_property(_t("background-image"), *tok, important);
			if(baseurl)
			{
				add_parsed_property(_t("background-image-baseurl"), baseurl, important);
			}

		} else if( !t_strncasecmp(tok->c_str(), _t("linear-gradient("), 16) ||
				   !t_strncasecmp(tok->c_str(), _t("conic-gradient("), 15) ||
				   !t_strncasecmp(tok->c_str(), _t("radial-gradient("), 16) )
		{
			/* Gradient paint syntax must reach background-image; the colour
			 * branch below would swallow it as an unresolvable colour. */
			add_parsed_property(_t("background-image"), *tok, important);
		} else if( value_in_list(tok->c_str(), background_repeat_strings) )
		{
			add_parsed_property(_t("background-repeat"), *tok, important);
		} else if( value_in_list(tok->c_str(), background_attachment_strings) )
		{
			add_parsed_property(_t("background-attachment"), *tok, important);
		} else if( value_in_list(tok->c_str(), background_box_strings) )
		{
			if(!origin_found)
			{
				add_parsed_property(_t("background-origin"), *tok, important);
				origin_found = true;
			} else
			{
				add_parsed_property(_t("background-clip"),*tok, important);
			}
		} else if( *tok == _t("/") )
		{
			/* bare slash separator: size tokens follow */
			size_open = true;
		} else if( value_in_list(tok->c_str(), _t("cover;contain")) )
		{
			/* keyword size, with or without a slash before it */
			size_val = *tok;
			size_n = 2;
		} else if( tok->find(_t('/')) != tstring::npos &&
				   tok->find(_t('/')) < tok->length() - 1 )
		{
			/* fused "<position>/<size>" token (the minified form) */
			tstring left = tok->substr(0, tok->find(_t('/')));
			tstring right = tok->substr(tok->find(_t('/')) + 1);
			if(!left.empty())
			{
				if(m_properties.find(_t("background-position")) != m_properties.end())
				{
					m_properties[_t("background-position")].m_value = m_properties[_t("background-position")].m_value + _t(" ") + left;
				} else
				{
					add_parsed_property(_t("background-position"), left, important);
				}
			}
			size_val = right;
			size_n = 1;
			size_open = true;
		} else if(	value_in_list(tok->c_str(), _t("left;right;top;bottom;center")) ||
					isdigit((unsigned char)(*tok)[0]) ||
					(*tok)[0] == _t('-')	||
					(*tok)[0] == _t('.')	||
					(*tok)[0] == _t('+'))
		{
			if(m_properties.find(_t("background-position")) != m_properties.end())
			{
				m_properties[_t("background-position")].m_value = m_properties[_t("background-position")].m_value + _t(" ") + *tok;
			} else
			{
				add_parsed_property(_t("background-position"), *tok, important);
			}
		} else if (web_color::is_color(tok->c_str()))
		{
			add_parsed_property(_t("background-color"), *tok, important);
		}
	}
	if(!size_val.empty())
	{
		add_parsed_property(_t("background-size"), size_val, important);
	}
}

void litehtml::style::parse_short_font( const tstring& val, bool important )
{
	/* CSS-wide keyword: every longhand takes it. apple.com's reset does
	 * '@layer sasskit{button{font:inherit}}' so its accordion/tab <button>s
	 * pick up the 28px semibold headline of the <h3> around them; tokenising
	 * "inherit" as a family name left them at the UA 'medium' size. */
	if(val == _t("inherit") || val == _t("unset"))
	{
		const tchar_t* kw = _t("inherit");
		add_parsed_property(_t("font-style"),   kw, important);
		add_parsed_property(_t("font-variant"), kw, important);
		add_parsed_property(_t("font-weight"),  kw, important);
		add_parsed_property(_t("font-size"),    kw, important);
		add_parsed_property(_t("line-height"),  kw, important);
		add_parsed_property(_t("font-family"),  kw, important);
		return;
	}
	add_parsed_property(_t("font-style"),	_t("normal"),	important);
	add_parsed_property(_t("font-variant"),	_t("normal"),	important);
	add_parsed_property(_t("font-weight"),	_t("normal"),	important);
	add_parsed_property(_t("font-size"),		_t("medium"),	important);
	add_parsed_property(_t("line-height"),	_t("normal"),	important);

	string_vector tokens;
	split_string(val, tokens, _t(" "), _t(""), _t("\""));

	int idx = 0;
	bool was_normal = false;
	bool is_family = false;
	tstring font_family;
	for(string_vector::iterator tok = tokens.begin(); tok != tokens.end(); tok++)
	{
		idx = value_index(tok->c_str(), font_style_strings);
		if(!is_family)
		{
			if(idx >= 0)
			{
				if(idx == 0 && !was_normal)
				{
					add_parsed_property(_t("font-weight"),		*tok, important);
					add_parsed_property(_t("font-variant"),		*tok, important);
					add_parsed_property(_t("font-style"),		*tok, important);
				} else
				{
					add_parsed_property(_t("font-style"),		*tok, important);
				}
			} else
			{
				if(value_in_list(tok->c_str(), font_weight_strings))
				{
					add_parsed_property(_t("font-weight"),		*tok, important);
				} else
				{
					if(value_in_list(tok->c_str(), font_variant_strings))
					{
						add_parsed_property(_t("font-variant"),	*tok, important);
					} else if( isdigit((unsigned char)(*tok)[0]) )
					{
						string_vector szlh;
						split_string(*tok, szlh, _t("/"));

						if(szlh.size() == 1)
						{
							add_parsed_property(_t("font-size"),	szlh[0], important);
						} else	if(szlh.size() >= 2)
						{
							add_parsed_property(_t("font-size"),	szlh[0], important);
							add_parsed_property(_t("line-height"),	szlh[1], important);
						}
					} else
					{
						is_family = true;
						font_family += *tok;
					}
				}
			}
		} else
		{
			font_family += *tok;
		}
	}
	add_parsed_property(_t("font-family"), font_family, important);
}

void litehtml::style::add_parsed_property( const tstring& name, const tstring& val, bool important )
{
	bool is_valid = true;
	string_map::iterator vals = m_valid_values.find(name);
	if (vals != m_valid_values.end())
	{
		if (!value_in_list(val, vals->second))
		{
			is_valid = false;
		}
	}

	if (is_valid)
	{
		props_map::iterator prop = m_properties.find(name);
		if (prop != m_properties.end())
		{
			/* CSS cascade among declarations for the same property: an
			 * !important declaration always beats a non-important one; within
			 * the same importance tier the higher (or, on a tie, the later,
			 * hence >=) specificity wins. This is what lets an external
			 * <link> rule of higher specificity survive a later, lower-
			 * specificity inline <style> rule even though the two sheets are
			 * applied in separate passes (master then document). */
			bool overwrite;
			if (important && !prop->second.m_important)
				overwrite = true;
			else if (!important && prop->second.m_important)
				overwrite = false;
			else
				overwrite = (m_cur_specificity >= prop->second.m_specificity);
			if (overwrite)
			{
				prop->second.m_value = val;
				prop->second.m_important = important;
				prop->second.m_specificity = m_cur_specificity;
			}
		}
		else
		{
			m_properties[name] = property_value(val.c_str(), important, m_cur_specificity);
		}
	}
}

void litehtml::style::remove_property( const tstring& name, bool important )
{
	props_map::iterator prop = m_properties.find(name);
	if(prop != m_properties.end())
	{
		if( !prop->second.m_important || (important && prop->second.m_important) )
		{
			m_properties.erase(prop);
		}
	}
}
