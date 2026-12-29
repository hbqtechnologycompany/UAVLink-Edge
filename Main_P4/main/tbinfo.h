#pragma once

/*
 * ThingsBoard chi nhan THONG TIN CO DINH cua thiet bi (ten, serial, phan cung, Drone ID, IP), gui bang
 * mot lan HTTP POST roi thoi: khong giu ket noi, khong cap nhat dinh ky. Chi gui lai khi app cap
 * token moi hoac chinh cac thong tin do doi. Task "cloud" goi, khong co task rieng.
 */
enum class TbState { None, Pending, Done, Failed };

void tbinfo_refresh();                                /* so noi dung voi lan da gui */
int tbinfo_set(const char *server, const char *token); /* server nullptr = giu nguyen */
void tbinfo_run();                                    /* goi moi giay khi da co mang */
TbState tbinfo_state();
const char *tbinfo_url();
int tbinfo_command(int argc, char **argv);            /* tb | tb <token> | tb send | tb off */
