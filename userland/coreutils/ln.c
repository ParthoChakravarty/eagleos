#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc != 3) {
        write_str_fd(2, "Usage: ln TARGET LINK_NAME\n");
        return 1;
    }

    int rc = sys_link(argv[1], argv[2]);
    if (rc < 0) {
        print_err("ln", argv[2], rc);
        return 1;
    }
    return 0;
}
