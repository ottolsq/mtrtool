#ifndef MTRTOOL_I18N_H
#define MTRTOOL_I18N_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bilingual zh/en string table.
 *
 * Architecture reference: docs/architecture.md section 7.
 * The default language is zh. Unknown keys return the key itself.
 */

typedef enum {
    I18N_LANG_ZH = 0,
    I18N_LANG_EN = 1
} i18n_lang_t;

void i18n_set_lang(i18n_lang_t lang);
i18n_lang_t i18n_get_lang(void);

/* Look up key in the active language; returns key when unknown. */
const char *i18n_get(const char *key);

/* Parse "zh"/"en"; returns 0 on success, -1 otherwise. */
int i18n_lang_from_string(const char *code, i18n_lang_t *out_lang);

/* Return canonical language code ("zh" or "en"). */
const char *i18n_lang_code(i18n_lang_t lang);

#ifdef __cplusplus
}
#endif

#endif /* MTRTOOL_I18N_H */
