%{
#ifndef _LEX_YY_C
#define _LEX_YY_C
#include <stdlib.h>
#include <string.h>
#include "parse.h"
#include "y.tab.h"
#include "string_proc.h"
// Add these declarations
int yycolumn = 1;
int yyprevcolumn = 1;
int yyprevlineno = 1;

long long int yyabsoluteoffset = 0; 
long long int yyprevoffset = 0; 


// 0x[0-9a-fA-F]{1,2}c     { 
//                           char temp[3] = {0}; // Max 2 hex digits + null terminator
//                           strncpy(temp, yytext + 2, yyleng - 3); // Skip "0x" and 'c'
//                           
//                           int value = (int)strtol(temp, NULL, 16);
//                           
//                           if(value > 255) {
//                               yyerror("Byte literal too large");
//                               fprintf(stderr, "Byte literal too large");
//                           }
// 
//                           yylval.vchar = (char)value;
//                           return TOK_CHAR;
//                         }

// This macro is called at the beginning of each rule's action
#define YY_USER_ACTION \
    yyprevlineno = yylineno; \
    yylloc.first_line = yylloc.last_line = yylineno; \
    yylloc.first_column = yycolumn; \
    yylloc.last_column = yycolumn + yyleng - 1; \
    yyprevcolumn = yycolumn; \
    yycolumn += yyleng; \
    yyprevoffset = yyabsoluteoffset; \
    yyabsoluteoffset += yyleng;

static char *strip_numeric_separators(const char *src) {
  size_t len = strlen(src);
  char *dst = malloc(len + 1);
  size_t j = 0;
  for (size_t i = 0; i < len; i++) {
    if (src[i] != '_') {
      dst[j++] = src[i];
    }
  }
  dst[j] = '\0';
  return dst;
}
%}
%option yylineno

%x FSTRING
%x TRIPLE_FSTRING

ESCAPE          \\(['"?\\abfnrtv]|[0-7]{1,3}|x[0-9a-fA-F]+)
CHAR            '([^'\\\n]|{ESCAPE})'
DEC_INT         0|[1-9](_?[0-9])*
%%
"fn"                    return FN;
"module"                return MODULE;
"let"                   return LET;
"in"                    return IN;
"and"                   return AND;
"()"                    return TOK_VOID;
"extern"                return EXTERN;
"true"                  return TRUE;
"false"                 return FALSE;
"match"                 return MATCH;
"with"                  return WITH;
"["                     return *yytext;
"]"                     return *yytext;
"import"                return IMPORT;
"open"                  return OPEN;
"..."                   return TRIPLE_DOT;
".."                    return DOUBLE_DOT;
"."                     return *yytext;
"type"                  return TYPE;
"test"                  return TEST_ID;
"of"                    return OF;
"if"                    return IF;
"then"                  return THEN;
"else"                  return ELSE;
"yield"                 return YIELD;
"&&"                    return DOUBLE_AMP;
"&"                     return AMPERSAND;
"||"                    return DOUBLE_PIPE;
"*"                     return *yytext;
"\\"                    return THUNK;
"for"                   return FOR;
"to"                    return *yytext;
[a-zA-Z_][a-zA-Z0-9_]*  {
                          if (strcmp(yytext, "__DIR__") == 0) {
                            const char *dir = pctx.import_current_dir;
                            yylval.vstr.chars = strdup(dir ? dir : ".");
                            yylval.vstr.length = strlen(yylval.vstr.chars);
                            yylval.vstr.hash = hash_string(yylval.vstr.chars, yylval.vstr.length);
                            return TOK_STRING;
                          }

                          int len = yyleng;
                          yylval.vident.chars = strdup(yytext); 
                          yylval.vident.length = len;
                          yylval.vident.hash = hash_string(yylval.vident.chars, len);
                          return IDENTIFIER;
                        }


(\.\.\/)*[a-zA-Z_][a-zA-Z0-9_\/]*  {
                          int len = yyleng;
                          yylval.vident.chars = strdup(yytext); 
                          yylval.vident.length = len;
                          yylval.vident.hash = hash_string(yylval.vident.chars, len);
                          return PATH_IDENTIFIER;
                        }

[a-zA-Z_][a-zA-Z0-9_]*\[\]  {

                          int len = yyleng;
                          yylval.vident.chars = strdup(yytext); 
                          yylval.vident.chars[yyleng-1] = 0;
                          yylval.vident.chars[yyleng-2] = 0;
                          yylval.vident.length = len;
                          yylval.vident.hash = hash_string(yylval.vident.chars, len);
                          return IDENTIFIER_LIST;
                        }

"_"                     return *yytext;


"`"                     { BEGIN(FSTRING); return FSTRING_START; }
<FSTRING>"`"            { BEGIN(INITIAL); return FSTRING_END; }
<FSTRING>"\\{"          { 
                          // Escaped opening brace - treat as literal text
                          yylval.vstr.chars = strdup("{");
                          yylval.vstr.length = 1;
                          yylval.vstr.hash = hash_string("{", 1);
                          return FSTRING_TEXT;
                        }
<FSTRING>"\\}"          { 
                          // Escaped closing brace - treat as literal text
                          yylval.vstr.chars = strdup("}");
                          yylval.vstr.length = 1;
                          yylval.vstr.hash = hash_string("}", 1);
                          return FSTRING_TEXT;
                        }
<FSTRING>"{"            { BEGIN(INITIAL); return FSTRING_INTERP_START; }
<FSTRING>[^`{\\]+       { 
                          int len = yyleng;
                          char *raw_str = strndup(yytext, len);
                          char *processed_str = process_escapes(raw_str, len);
                          free(raw_str);
                          yylval.vstr.chars = processed_str;
                          yylval.vstr.length = strlen(processed_str);
                          yylval.vstr.hash = hash_string(processed_str, yylval.vstr.length);
                          return FSTRING_TEXT;
                        }
<FSTRING>\\[^{}]        {
                          // Handle other escape sequences in f-strings
                          int len = yyleng;
                          char *raw_str = strndup(yytext, len);
                          char *processed_str = process_escapes(raw_str, len);
                          free(raw_str);
                          yylval.vstr.chars = processed_str;
                          yylval.vstr.length = strlen(processed_str);
                          yylval.vstr.hash = hash_string(processed_str, yylval.vstr.length);
                          return FSTRING_TEXT;
                        }


"```"                   { BEGIN(TRIPLE_FSTRING); return FSTRING_START; }
<TRIPLE_FSTRING>"```"   { BEGIN(INITIAL); return FSTRING_END; }
<TRIPLE_FSTRING>"{"     { BEGIN(INITIAL); return FSTRING_INTERP_START; }
<TRIPLE_FSTRING>[^`{]+  { 
                          int len = yyleng;
                          char *raw_str = strndup(yytext, len);
                          // Trim first and last newline if present

                          if (raw_str[0] == '\n') {
                            raw_str++;
                            len--;
                          }
                          if (len > 0 && raw_str[len-1] == '\n') {
                            raw_str[len-1] = '\0';
                            len--;
                          }
                          char *processed_str = process_escapes(raw_str, len);
                          yylval.vstr.chars = processed_str;
                          yylval.vstr.length = strlen(processed_str);
                          yylval.vstr.hash = hash_string(processed_str, yylval.vstr.length);
                          return FSTRING_TEXT;
                        }
"}"                     { 
                          if (YYSTATE == FSTRING) {
                            return FSTRING_INTERP_END;
                          } else {
                            BEGIN(FSTRING); 
                            return FSTRING_INTERP_END;
                          }
                        }

\"([^\"\n]|\\.)*\"      {
                          int len = yyleng - 2;
                          char *raw_str = strndup(yytext + 1, len); // remove surrounding " chars
                          char *processed_str = process_escapes(raw_str, len); // process escape sequences
                          free(raw_str);
                          yylval.vstr.chars = processed_str;
                          yylval.vstr.length = strlen(processed_str);
                          yylval.vstr.hash = hash_string(processed_str, yylval.vstr.length);
                          return TOK_STRING;
                        }


-?[0-9]+(\.[0-9]*)?f    {
                          yylval.vfloat = strtof(yytext, NULL);
                          return FLOAT;
                        }

{DEC_INT}u64            {
                          char *clean = strip_numeric_separators(yytext);
                          yylval.vint64 = strtoull(clean, NULL, 10);
                          free(clean);
                          return UINT64;
                        }
-?{DEC_INT}             { 
                          char *clean = strip_numeric_separators(yytext);
                          yylval.vint = (int)strtol(clean, NULL, 10);
                          free(clean);
                          return INTEGER;
                        }

0x[0-9a-fA-F]+          { 
                          // hexadecimal int
                          yylval.vint = (int)strtol(yytext, NULL, 16);
                          return TOK_CHAR;
                        }

-?[0-9]*\.([0-9]*[1-9]|[0-9][0-9]*)? {
                        yylval.vdouble = atof(yytext);
                        return DOUBLE;
                        }

"|>"                    return PIPE;
"@@"                    return DOUBLE_AT;
"@"                     return AT;

[-()<>=+/;{},|]        {
                          /*printf("operator '%s'", yytext);*/
                          return *yytext;
                        }

"%"             return MODULO;
">="            return GE;
"<="            return LE;
"=="            return EQ;
"!="            return NE;
"!"             return BANG;
"::"            return DOUBLE_COLON;
":"             return *yytext;
"->"            return ARROW;
"."             return *yytext;
"#".*           ;       /* ignore comments starting with # */

  
[ \t]+          ;       /* ignore whitespace */
\n              { yycolumn = 1; }      

"'\\n'"         { yylval.vchar = '\n'; return TOK_CHAR; }
"'\\t'"         { yylval.vchar = '\t'; return TOK_CHAR; }
"'\\''"         { yylval.vchar = '\''; return TOK_CHAR; }
"'\\0'"         { yylval.vchar = '\0'; return TOK_CHAR; }

{CHAR}          { 
                    /* Matched a character literal */
                    /* You might want to return a token here, e.g., return CHAR_LITERAL; */
                    yylval.vchar = *(yytext + 1);
                    return TOK_CHAR;
                }

[$*+\-/=>@^|%<~]([&$*+\-/=>@^|%<!.:\?~]*)       {
                    // special identifiers for declaring binops
                    int len = yyleng;
                    yylval.vident.chars = strdup(yytext); 
                    yylval.vident.length = len;
                    yylval.vident.hash = hash_string(yylval.vident.chars, len);
                    return IDENTIFIER;
                }


.               { char err[64]; snprintf(err, sizeof(err), "Unknown character: %s", yytext); yyerror(err); }
%%
void lexer_reset(void) {
    BEGIN(INITIAL);
}

int yywrap(void) {
    return 1;
}
#endif _LEX_YY_C
