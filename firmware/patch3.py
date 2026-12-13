import io
p="main/ui.h"
s=io.open(p,encoding="utf-8").read()
s=s.replace("void ui_next_skin(void);","void ui_next_skin(void);\nvoid ui_next_page(void);")
io.open(p,"w",encoding="utf-8",newline="\n").write(s)

p="main/ui.c"
s=io.open(p,encoding="utf-8").read()
s=s.replace('''void ui_next_skin(void)
{''','''void ui_next_page(void)
{
    board_lvgl_lock();
    ui_show_page(s_page + 1);
    board_lvgl_unlock();
}

void ui_next_skin(void)
{''')
io.open(p,"w",encoding="utf-8",newline="\n").write(s)

p="main/cmd.c"
s=io.open(p,encoding="utf-8").read()
s=s.replace('''    case 'k':
        ui_next_skin();
        ESP_LOGI(TAG, "next skin");
        break;''','''    case 'k':
        ui_next_skin();
        ESP_LOGI(TAG, "next skin");
        break;
    case 'g':
        ui_next_page();
        ESP_LOGI(TAG, "next page");
        break;''')
s=s.replace('t=pause s=stop d=drums c=chord i=info','t=pause s=stop d=drums c=chord i=info g=next page')
io.open(p,"w",encoding="utf-8",newline="\n").write(s)
print("ok")
